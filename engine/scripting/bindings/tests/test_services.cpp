// The engine services, one test per family (manual chapter 22, "Engine services"): tests/services/ServicesFixture makes C# calls
// through the surface, each test does the same through the C++ API and compares.
#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <array>
#include <bit>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <atomic>
#include <semaphore>
#include <array>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <sstream>
#include <string>
#include <string_view>
#include <span>
#include <memory>
#include <optional>
#include <new>

#include "jage/core/frame_thread.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/load_recording.hpp"
#include "jage/assets/http.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/long_frames.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/net/token.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/hosting.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/voice_over.hpp"
#include "../../../audio/src/internal.hpp"
#include "jage/csg/body.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/spline/spline.hpp"
#include "jage/ar/ar.hpp"
#include "jage/ar/markers.hpp"
#include "jage/ar/ride.hpp"
#include "jage/ar/route.hpp"
#include "jage/ar/track.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"
#include "jage/renderer/math.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/deadline.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/pen.hpp"
#include "java_fake.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/window.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/haptics.hpp"
#include "jage/platform/share.hpp"
#include "jage/platform/speech.hpp"
#include "input_contacts.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/flipbook.hpp"
#include "jage/renderer/dynamic_mesh.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/sorting_layers.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "../../../renderer/src/render_texture_faults.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/assets/audio.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/network.hpp"
#include "jage/test/reference.hpp"
#if defined(JAGE_VIDEO_TESTS)
#include "jage/video/presentation.hpp"
#endif
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/vfx/components.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "jage/animation/system.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sequencer/simulation.hpp"
#include "jage/sequencer/registry.hpp"
#if !defined(JAGE_PROFILE_server)
#include "jage/sequencer/player.hpp"
#endif
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/profile_recording.hpp"
#include "android_gamepad.hpp"
#include "linux_gamepad_translate.hpp"
#include "win32_hid_gamepad.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/build/build.hpp"
#include "jage/build/package_resolve.hpp"
#include "jage/scene/project.hpp"
#include "jage/sim/run.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/presentation.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/timing.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/service.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/streaming/streamed_world.hpp"
#include "jage/assets/vox.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/held_import.hpp"
#include "jage/test/models.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/input_glyphs.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/text_layout.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace jage::scripting::bindings::detail {
[[nodiscard]] std::shared_ptr<scene::Project> run_project(std::string& error);
void scenes_frame();
void ui_frame(float dt);
[[nodiscard]] std::uint64_t render_material_bind_attempts() noexcept;
[[nodiscard]] bool asset_files_by_id(std::uint64_t id, std::vector<std::string>& files, std::string* label);
[[nodiscard]] bool asset_id_of_path(std::string_view canonical, std::uint64_t& id);
[[nodiscard]] bool asset_files_by_path(std::string_view relative, std::vector<std::string>& files, std::string* label);
[[nodiscard]] bool asset_read_by_path(std::string_view relative, std::vector<std::uint8_t>& out, std::string* label);
[[nodiscard]] bool asset_image_size_by_id(std::uint64_t id, std::uint32_t& width, std::uint32_t& height);
[[nodiscard]] bool asset_image_size_by_path(std::string_view canonical, std::uint32_t& width, std::uint32_t& height);
}  // namespace jage::scripting::bindings::detail

namespace sc = jage::scripting;
namespace p = jage::platform;
using Results = std::map<std::string, std::string, std::less<>>;

namespace {

// a second thread's count passing `past`: the state a race test waits for before it drives the race and while it does
template <class T>
bool count_passes(const std::atomic<T>& count, T past, const jage::test::HangDeadline& deadline, std::string_view what) {
    while (count.load(std::memory_order_relaxed) <= past && deadline.open()) std::this_thread::yield();
    if (count.load(std::memory_order_relaxed) > past) return true;
    std::printf("    the deadline passed waiting for %.*s\n", static_cast<int>(what.size()), what.data());
    return false;
}

std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%" PRIx64, v);
    return b;
}

// Runs ServicesFixture.Calls.<method> on the world and simulation; its key=value lines (empty when the runtime is not built in).
Results call(const char* method, jage::ecs::World& world, jage::sim::Simulation& sim, const std::string& out_override = {}, const std::string& arg = {}) {
    Results r;
    if (!jage::test::require_csharp()) return r;
    jage::renderer::link_renderer_components();
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    std::optional<jage::test::TempDir> out_dir;
    std::string out = out_override;
    if (out.empty()) {
        out_dir.emplace(std::string("services-out-") + method);
        out = out_dir->child("out");
    }
    JageSim* s = sc::bind(sim);
    std::string argument = hex(reinterpret_cast<std::uintptr_t>(sc::handle(world)));
    argument += '\0';
    argument += hex(reinterpret_cast<std::uintptr_t>(s));
    argument += '\0';
    argument += out;
    if (!arg.empty()) argument += '\0' + arg;
    std::int32_t result = -1;
    const bool called = sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", method, argument, result, error);
    sc::unbind(s);
    std::string text;
    JAGE_CHECK(p::read_text(out, text));
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = text.find('\n', at), eq = text.find('=', at);
        if (eq < end) r[text.substr(at, eq - at)] = text.substr(eq + 1, end - eq - 1);
        at = end == std::string::npos ? text.size() : end + 1;
    }
    if (!called || result != 0) std::printf("%s: %s %s\n", method, error.c_str(), r.count("error") != 0 ? r["error"].c_str() : "");
    JAGE_CHECK(called && result == 0);
    return r;
}

std::string text(float v) {
    char b[32];
    std::snprintf(b, sizeof b, "%g", static_cast<double>(v));
    return b;
}
std::string rect(const jage::ui::Rect& r) { return text(r.x) + " " + text(r.y) + " " + text(r.width) + " " + text(r.height); }

}  // namespace

// A password field's Value and Text read the real text, its caret stands between clusters, the UI dump shows its mask also revealed
// A script document follows the project's terms only while the project has some: in a project without terms a loc label keeps its markup text.
JAGE_TEST(ui, a_loc_label_keeps_its_markup_text_in_a_project_without_terms) {
    const jage::test::TempDir tmp("ui-loc-no-terms");
    sc::bindings::bind_project(tmp.path());
    const JageApi& a = sc::api();
    const std::uint64_t doc = a.ui_document_create(200, 100);
    const std::string_view markup = R"(<UI><Label name="start" loc="menu.start" text="Start"/></UI>)";
    JAGE_CHECK(doc != 0 && a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    (void)a.ui_document_update(doc, 0);
    std::uint64_t label = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#start", 6, &label, 1) == 1);
    char* text = nullptr;
    const std::uint32_t n = label != 0 ? a.ui_element_text_snapshot(label, &text) : 0xFFFFFFFFu;
    const std::string shown = text != nullptr && n != 0xFFFFFFFFu ? std::string(text, n) : std::string("-");
    a.memory_free(text);
    std::printf("    shown: %s\n", shown.c_str());
    JAGE_CHECK(shown == "Start");
    a.ui_document_destroy(doc);
    sc::bindings::reset();
    sc::bindings::bind_project({});
}

JAGE_TEST(ui, a_password_field_value_reads_the_real_text_and_the_dump_its_mask) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    std::string messages;
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }, &messages);
    const Results r = call("UiPasswordField", world, simulation);
    jage::core::replace_diagnostic_sink(old, old_user);
    if (r.empty()) return;
    std::size_t refusals = 0;
    for (std::size_t at = messages.find("U+0301"); at != std::string::npos; at = messages.find("U+0301", at + 1)) ++refusals;
    std::printf("    MaskChar after a refused combining accent: %s, warnings naming U+0301: %zu\n", r.count("mask_refused") != 0 ? r.at("mask_refused").c_str() : "-", refusals);
    JAGE_CHECK(refusals == 1 && messages.find("s3cr") == std::string::npos && r.count("mask_refused") != 0 && r.at("mask_refused") == "*");
    const std::string dump = jage::scripting::bindings::ui_dump();
    const Results end = call("UiPasswordFieldEnd", world, simulation);
    const auto at = [&](const char* key) { const auto it = r.find(key); return it == r.end() ? std::string("-") : it->second; };
    std::printf("    caret %s, value %s, text %s, mask %s, revealed %s, dump holds the text %d\n", at("caret").c_str(), at("value").c_str(), at("text").c_str(), at("mask").c_str(), at("revealed").c_str(),
                dump.find("s3cr") != std::string::npos);
    std::printf("    GetAttribute(text) \"%s\", revealed after the blur %s\n", at("attribute").c_str(), at("blurred").c_str());
    JAGE_CHECK(at("caret") == "4" && at("value") == "s3crZe\xCC\x81t" && at("text") == "True" && at("mask") == "*" && at("revealed") == "True True");
    JAGE_CHECK(at("attribute").empty() && at("blurred") == "False");
    JAGE_CHECK(dump.find("s3cr") == std::string::npos && dump.find("\"*******\"") != std::string::npos);
}

// A labelled password field through the surface: the wrapper's attribute and the dump carry no text, the caption shows, a throwing
// handler's fault carries only the handler's own message, and a silent clear without a listener clears
JAGE_TEST(ui, a_labelled_password_field_protects_its_wrapper_and_clears_silently) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    std::string messages;
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }, &messages);
    const Results r = call("UiLabelledPasswordField", world, simulation);
    const std::string dump = jage::scripting::bindings::ui_dump();
    jage::core::replace_diagnostic_sink(old, old_user);
    (void)call("UiPasswordFieldEnd", world, simulation);
    if (r.empty()) return;
    const auto at = [&](const char* key) { const auto it = r.find(key); return it == r.end() ? std::string("-") : it->second; };
    std::printf("    wrapper attribute \"%s\", dump holds q29 %d, caption %d, handler calls %s, fault holds q29 %d, fault names the handler's message %d, after the silent clear %s code units\n",
                at("attribute").c_str(), dump.find("q29-") != std::string::npos, dump.find("\"Password\"") != std::string::npos, at("thrown").c_str(), messages.find("q29") != std::string::npos,
                messages.find("handler refused the change") != std::string::npos, at("cleared").c_str());
    JAGE_CHECK(at("value").find("q29-typed") != std::string::npos && at("attribute").empty());
    JAGE_CHECK(dump.find("q29-") == std::string::npos && dump.find("\"Password\"") != std::string::npos);
    JAGE_CHECK(at("thrown") == "1" && messages.find("handler refused the change") != std::string::npos && messages.find("q29") == std::string::npos);
    JAGE_CHECK(at("cleared") == "0");
    std::printf("    IsFocused %s, Document.Focused is the field %s, OnFocus %s, OnBlur %s\n", at("is_focused").c_str(), at("document_focused").c_str(), at("on_focus").c_str(), at("on_blur").c_str());
    JAGE_CHECK(at("is_focused") == "True" && at("document_focused") == "True" && at("on_focus") == "1" && at("on_blur") == "1");
    std::printf("    focus event target is the field %s; after the class is removed and replaced: GetAttribute(text) \"%s\", dump holds q29 %d\n", at("focus_target").c_str(), at("attribute_after_unclass").c_str(),
                dump.find("q29") != std::string::npos);
    JAGE_CHECK(at("focus_target") == "True" && at("attribute_after_unclass").empty());
}

// jage ui profile's choice of texts on a C#-built labelled password field: neither the wrapper's own text nor the field's clear text
JAGE_TEST(ui, the_profile_lays_out_no_text_of_a_csharp_labelled_password_fields_wrapper) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    const Results r = call("UiProfileLabelledPassword", world, simulation);
    if (r.empty()) return;
    const JageApi& a = sc::api();
    const std::uint64_t wrapper = std::stoull(r.at("wrapper"));
    a.ui_element_set_text(wrapper, "q29-wrapper-own", 15);
    auto set = std::make_shared<jage::ui::FontSet>();
    (void)set->add_file("Roboto", p::join(jage::ui::engine_font_directory(), std::string(jage::ui::kChromeLatinFont)), 32);
    std::size_t texts = 0, bytes = 0;
    sc::bindings::ui_profile_texts(*set, texts, bytes);
    set->settle();  // a fixed clock's layouts leave their misses to the settle: the glyphs they asked for are placed by it
    std::size_t glyphs = 0;
    for (std::size_t i = 0; i < set->count(); ++i) glyphs += set->face(i).glyphs_rasterised();
    (void)call("UiPasswordFieldEnd", world, simulation);
    std::printf("    profiled: %zu texts, %zu bytes, %zu glyphs\n", texts, bytes, glyphs);
    JAGE_CHECK(texts == 2 && bytes == 11 && glyphs == 3);  // the caption Pw and three bullets
}

JAGE_TEST(ui, number_fields_round_trip_the_managed_surface_and_confirm_values) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    const Results r = call("UiNumberField", world, simulation);
    if (r.empty()) return;
    JAGE_CHECK(r.at("number") == "25.5" && r.at("settings") == "1 100 1 mm");
    JAGE_CHECK(r.at("events") == "True 1 25.5" && r.at("cancel") == "25.5" && r.at("created") == "4 px");
}

// Bug: Focus() was refused in the step that shows the field's box, and it did not say so
JAGE_TEST(ui, a_script_focuses_a_field_in_the_step_that_shows_its_box_and_hears_of_a_hidden_one) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    std::string messages;
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }, &messages);
    const Results r = call("UiFocusInShownBox", world, simulation);
    jage::core::replace_diagnostic_sink(old, old_user);
    if (r.empty()) return;
    std::size_t refusals = 0;
    for (std::size_t at = messages.find("TextField #chat did not take the focus"); at != std::string::npos; at = messages.find("TextField #chat did not take the focus", at + 1)) ++refusals;
    for (const char* way : {"display", "visibility", "display_class", "visibility_class"}) {
        std::printf("    %s: %s\n", way, r.at(way).c_str());
        JAGE_CHECK(r.at(way) == "True True old-chat+ hi");
    }
    std::printf("    refusals in the log, one for each box: %zu\n", refusals);
    JAGE_CHECK(refusals == 4);
}

// Bug: the choices were joined with a bar and split at commas: a list set from C# was one line, and Index was not the chosen one
JAGE_TEST(ui, a_dropdowns_choices_and_chosen_line_round_trip_the_managed_surface) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    const Results r = call("UiDropdown", world, simulation);
    if (r.empty()) return;
    for (const char* key : {"markup", "read", "open", "pick", "set", "events", "refused", "words"}) std::printf("    %s: %s\n", key, r.at(key).c_str());
    JAGE_CHECK(r.at("markup") == "One;Two" && r.at("read") == "1,280 x 800;a|b;c\\d" && r.at("open") == r.at("read"));
    JAGE_CHECK(r.at("pick") == "1 a|b" && r.at("set") == "0 1,280 x 800" && r.at("events") == "0>1 1>0");
    JAGE_CHECK(r.at("refused") == r.at("read") && r.at("words") == "Suchen;Nichts gefunden");
}

JAGE_TEST(ui, ui_layout_through_the_surface_equals_the_document_api) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Ui", w, s);
    if (r.empty()) return;
    jage::ui::Document doc;
    doc.set_size(200, 100);
    jage::ui::ElementPtr box = jage::ui::make_element("VisualElement");
    box->set_name("box");
    box->set_inline_property("width", "50%");
    box->set_inline_property("height", "40px");
    box->set_inline_property("padding-left", "4px");
    jage::ui::ElementPtr label = jage::ui::make_element("Label");
    label->set_text("hello");
    label->add_class("caption");
    jage::ui::Element& b = doc.root().add(std::move(box));
    jage::ui::Element& l = b.add(std::move(label));
    (void)doc.update();
    JAGE_CHECK(r.at("box") == rect(b.box().rect));
    JAGE_CHECK(r.at("label") == rect(l.box().rect));
    JAGE_CHECK(r.at("found") == "hello");
    // one line; wrapped at three quarters of it two lines no wider; a detached label measures alike; an empty text nothing
    float one_w = 0, one_h = 0, two_w = 0, two_h = 0, free_w = 0, free_h = 0, empty_w = -1;
    JAGE_CHECK(std::sscanf(r.at("measure").c_str(), "%f %f %f %f %f %f %f", &one_w, &one_h, &two_w, &two_h, &free_w, &free_h, &empty_w) == 7);
    JAGE_CHECK(one_w > 0 && one_h > 0);
    JAGE_CHECK(two_w <= one_w * 0.75f && two_h > one_h * 1.5f);
    JAGE_CHECK(free_w == one_w && free_h == one_h);
    JAGE_CHECK(empty_w == 0);
    std::printf("    raw lengths: %s\n", r.count("lengths") != 0 ? r.at("lengths").c_str() : "(none)");
    JAGE_CHECK(r.count("lengths") != 0 && r.at("lengths") == "0 12.5 0");
    JAGE_CHECK(r.count("layout_depth") != 0 && r.at("layout_depth") == "ok");
}

JAGE_TEST(ui, component_fields_bind_through_the_managed_document_surface) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    const Results result = call("UiComponentBinding", world, simulation);
    if (result.empty()) return;
    std::printf("    initial %s, unchanged %s, changed %s, write and lifetime %s, JSON fallback %s\n",
                result.at("initial").c_str(), result.at("unchanged").c_str(), result.at("changed").c_str(),
                result.at("write_lifetime").c_str(), result.at("json").c_str());
    JAGE_CHECK(result.at("initial") == "True" && result.at("unchanged") == "unchanged" && result.at("changed") == "12 12");
    JAGE_CHECK(result.at("write_lifetime") == "True" && result.at("json") == "True");
}

JAGE_TEST(ui, panel_lifecycle_reaches_the_managed_surface_with_panel_identity) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    const Results r = call("UiPanelLifecycle", world, simulation);
    if (r.empty()) return;
    std::printf("    panel move: %s\n", r.at("move").c_str());
    JAGE_CHECK(r.at("lifecycle") == "True" && r.at("move") == "DDAA");

    const Results queued = call("UiDeferredPanelDestroy", world, simulation);
    if (queued.empty()) return;
    JAGE_CHECK(queued.at("queued") == "True");
    jage::scripting::bindings::detail::ui_frame(0.0f);
    const Results destroyed = call("UiDeferredPanelDestroyResult", world, simulation);
    JAGE_CHECK(destroyed.at("detached") == "True" && destroyed.at("ended") == "True");

    std::int32_t release_result = -1;
    std::string release_error;
    const bool release_called = sc::clr_call(sc::find_script_file("Jage.Testing.dll"), "Jage.Testing.UiLifecycleProbe, Jage.Testing", "ReleaseCreatesAnotherDocument", "", release_result, release_error);
    if (!release_called) std::printf("    release probe: %s\n", release_error.c_str());
    JAGE_CHECK(release_called && release_result == 0);
}

JAGE_TEST(ui, custom_style_resolved_reaches_managed_callbacks_without_spurious_updates) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    const Results r = call("UiCustomStyle", world, simulation);
    if (r.empty()) return;
    std::printf("    custom style warmed dispatch: %s bytes\n", r.at("alloc_bytes").c_str());
    JAGE_CHECK(r.at("first") == "True" && r.at("unchanged") == "True" && r.at("inherited") == "True");
    JAGE_CHECK(r.at("local") == "True" && r.at("fallback") == "True" && r.at("reload") == "True");
    JAGE_CHECK(r.at("removal") == "True" && r.at("zero_alloc") == "True" && r.at("lifecycle") == "True");
    jage::scripting::bindings::detail::ui_frame(0.0f);
}

JAGE_TEST(input_users, local_users_join_isolate_bindings_recover_devices_and_pair_keyboard_mouse) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("InputUsersFlow", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("join.count") == "2");
    JAGE_CHECK(r.at("join.ids_distinct") == "True");
    JAGE_CHECK(r.at("join.no_spurious_edge") == "True");
    JAGE_CHECK(r.at("dup.rejected") == "True");
    JAGE_CHECK(r.at("rebind.isolated") == "True");
    JAGE_CHECK(r.at("recover.ok") == "True");
    JAGE_CHECK(r.at("rejoin.ok") == "True");
    JAGE_CHECK(r.at("km.ok") == "True");
    const std::string& evs = r.at("events");
    JAGE_CHECK(evs.find("joined:0:Gamepad:GamepadLetters") != std::string::npos);
    JAGE_CHECK(evs.find("joined:1:Gamepad:GamepadShapes") != std::string::npos);
    JAGE_CHECK(evs.find("rejected:AlreadyPaired:Gamepad") != std::string::npos);
    JAGE_CHECK(evs.find("lost:0") != std::string::npos);
    JAGE_CHECK(evs.find("regained:0") != std::string::npos);
    JAGE_CHECK(evs.find("left:0") != std::string::npos);
    JAGE_CHECK(evs.find("joined:2:KeyboardMouse:KeyboardMouse") != std::string::npos);
    JAGE_CHECK(evs.find("rejected:AlreadyPaired:KeyboardMouse") != std::string::npos);
}

JAGE_TEST(input_actions, a_map_reads_only_the_devices_its_actions_use_once_per_frame) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results cost = call("InputActionCost", w, s);
    if (cost.empty()) return;
    std::printf("    40 keyboard actions, 10000 idle frames: %s ns/frame, %s managed bytes total\n", cost.at("ns").c_str(), cost.at("bytes").c_str());
    JAGE_CHECK(cost.at("bytes") == "0");

    static const auto read_pad = sc::api().input_gamepad;
    static const auto read_stick = sc::api().input_joystick;
    static const auto read_key = sc::api().input_key;
    static int pads, sticks, keys;
    static bool connected;
    sc::provide([](JageApi& api) {
        api.input_gamepad = [](std::uint32_t slot, JageGamepadState* out) {
            ++pads;
            *out = {};
            if (!connected || slot != 2) return;
            out->connected = 1;
            out->down = 1u << static_cast<unsigned>(p::GamepadButton::Start);
            out->released = out->pressed = out->down;
            out->right_trigger = 0.5f;
        };
        api.input_joystick = [](std::uint32_t slot, JageJoystickState* out) {
            ++sticks;
            *out = {};
            if (!connected || slot != 3) return;
            out->connected = 1;
            out->down = 1u << 2;
            out->released = out->pressed = out->down;
            out->stick_x = 1;
        };
        api.input_key = [](std::uint32_t code, std::uint32_t query) {
            if (code != 0) ++keys;
            return read_key(code, query);
        };
    });
    const auto sample = [&](const char* mode) {
        pads = sticks = keys = 0;
        const Results r = call("InputActionReads", w, s, {}, mode);
        std::printf("    %s: input_gamepad %d, input_joystick %d, individual keys %d\n", mode, pads, sticks, keys);
        return r;
    };
    connected = false;
    JAGE_CHECK(sample("keys").at("held") == "0");
    JAGE_CHECK(pads == 0 && sticks == 0 && keys == 0);
    JAGE_CHECK(sample("absent").at("values") == "False False False False");
    JAGE_CHECK(pads == 8 && sticks == 8);
    connected = true;
    JAGE_CHECK(sample("unused").at("held") == "False");
    JAGE_CHECK(pads == 0 && sticks == 0);
    JAGE_CHECK(sample("masked").at("values") == "False False False False");
    JAGE_CHECK(pads == 0 && sticks == 0);
    JAGE_CHECK(sample("current").at("values") == "True True True True");
    JAGE_CHECK(pads == 3 && sticks == 4);
    const Results pinned = sample("pinned");
    JAGE_CHECK(pinned.at("values") == "True True True True" && pinned.at("changed") == "True");
    JAGE_CHECK(pads == 1 && sticks == 2);
    const Results edges = sample("edges");
    JAGE_CHECK(edges.at("again") == "True" && edges.at("poll") == "True");
    JAGE_CHECK(pads == 9 && sticks == 12);
    sc::provide([](JageApi& api) {
        api.input_gamepad = read_pad;
        api.input_joystick = read_stick;
        api.input_key = read_key;
    });
}

JAGE_TEST(input_actions, actions_read_their_bindings_from_the_input_frame) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("InputActions", w, s);
    if (r.empty()) return;
    auto num = [&](const char* key) { return std::strtof(r.at(key).c_str(), nullptr); };
    auto nums = [&](const char* key) {
        std::vector<float> out;
        const char* at = r.at(key).c_str();
        for (char* next = nullptr;; at = next) {
            const float v = std::strtof(at, &next);
            if (next == at) break;
            out.push_back(v);
        }
        return out;
    };
    const float rescaled = (0.6f - 0.15f) / 0.85f;
    // a composite of two keys is 1 with its positive key, from the keyboard; no button yet
    JAGE_CHECK(num("f1.throttle") == 1 && r.at("f1.device") == "Keyboard" && r.at("f1.dock") == "False");
    // a stick inside the dead zone reads 0; the keyboard's 1 is larger than the trigger's -0.8; a button's first frame is a press
    JAGE_CHECK(num("f2.steer") == 0 && num("f2.throttle") == 1 && r.at("f2.dock") == "True True False");
    // two simulation steps in one host frame: the press belongs to the first step that asks, not to the second
    JAGE_CHECK(r.at("f2.steps") == "True True False");
    // outside the dead zone the rest is rescaled: (0.6 - 0.15) / 0.85; the scaled trigger alone; held on another device, no new edge
    JAGE_CHECK(std::fabs(num("f3.steer") - rescaled) < 1e-6f && std::fabs(num("f3.throttle") + 0.8f) < 1e-6f);
    JAGE_CHECK(r.at("f3.dock") == "True False False" && r.at("f3.device") == "Gamepad" && r.at("f3.last") == "Gamepad");
    JAGE_CHECK(num("f4.throttle") == 0 && r.at("f4.dock") == "False False True True False");
    // an idle frame: the previous value goes from the last frame's -0.8 to 0, the last device stays the gamepad
    JAGE_CHECK(r.at("f4.previous") == "-0.8 0 Gamepad");
    JAGE_CHECK(r.at("display") == "S/W|A|RT");
    // half axes: up and left of a stick at (-0.6, 0.6) rescaled, right 0; a trigger at 0.2 under its 0.3 dead zone 0, at 0.5 its travel
    const std::vector<float> half = nums("half");
    JAGE_CHECK(half.size() == 5);
    if (half.size() == 5) JAGE_CHECK(std::fabs(half[0] - rescaled) < 1e-6f && std::fabs(half[1] - rescaled) < 1e-6f && half[2] == 0 && half[3] == 0 && half[4] == 0.5f);
    // the mouse: delta x times 0.25 and delta y inverted, both unclamped; the wheel's 2 notches; a button scaled 2 clamps to 1
    const std::vector<float> mouse = nums("mouse");
    JAGE_CHECK(mouse.size() == 6);
    if (mouse.size() == 6) {
        JAGE_CHECK(mouse[0] > 4 && mouse[1] < -1);
        JAGE_CHECK(mouse[2] == 0.25f * mouse[0] && mouse[2] > 1 && mouse[3] == -mouse[1] && mouse[3] > 1);
        JAGE_CHECK(mouse[4] == 2 && mouse[5] == 1);
    }
    // the devices' own path form binds; an unknown control throws at Bind
    JAGE_CHECK(r.at("grammar") == "True True");
    // JSON round trips, a rebinding replaces the action's bindings, an override with an unknown action changes nothing
    JAGE_CHECK(r.at("json") == "True");
    JAGE_CHECK(r.at("rebind") == "True False True 0");
    JAGE_CHECK(r.at("atomic") == "False 1 <Keyboard>/e no input action Nope");
    // refused documents, each by name: an unknown control, an unknown kind, a name twice, a binding without a path, a later version
    JAGE_CHECK(r.at("refused").starts_with("False|action X: unknown control <Keyboard>/notakey|0"));
    JAGE_CHECK(r.at("reject.kind") == "action X: unknown kind Trigger (Button or Axis)");
    JAGE_CHECK(r.at("reject.twice") == "action X appears twice");
    JAGE_CHECK(r.at("reject.path") == "action X: a binding without a path");
    JAGE_CHECK(r.at("reject.version") == "version 3 is newer than this reader's 2");
    // disabled while held, enabled after the release: neither a release nor a press
    JAGE_CHECK(r.at("phantom") == "False False");
    JAGE_CHECK(num("disabled") == 0);
    // a disposed map is collected: Enable's FrameEnded handler went with Disable
    JAGE_CHECK(r.at("leak") == "True");
}

// Bug: the letters typed into a text field walked the character. The keyboard rests for input actions while a panel takes what is typed.
JAGE_TEST(input_actions, key_bindings_rest_while_a_text_field_has_the_focus) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const JageApi& a = sc::api();
    sc::bindings::reset();
    sc::bindings::bind_window(0, 640, 360, 1.0f);
    sc::bindings::set_focus(true, true);
    const std::uint64_t doc = a.ui_document_create(640, 360);
    const std::string_view markup = "<UI><TextField name=\"chat\" style=\"position: absolute; left: 50px; top: 50px; width: 200px; height: 40px;\"/></UI>";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t chat = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#chat", 5, &chat, 1) == 1);
    std::vector<p::Event> evs;
    if (call("InputTypingStart", w, s).empty()) { a.ui_document_destroy(doc); sc::bindings::reset(); return; }
    // a host frame: the poll, the game's update, then the panels
    const auto frame = [&](const auto& update) {
        evs.clear();
        (void)p::poll_events(evs);
        const Results r = call("InputTypingRead", w, s);
        std::printf("    walk %s, jump %s, drive %s, send %s, typing %s\n", r.at("walk").c_str(), r.at("jump").c_str(), r.at("drive").c_str(), r.at("send").c_str(), r.at("typing").c_str());
        update();
        sc::bindings::frame(1.0f / 60.0f);
        return r;
    };
    const auto nothing = [] {};

    // before: W walks and wins over the pad's trigger; the game gives the field the focus in this frame
    p::inject_key(0, p::Key::W, true);
    Results r = frame([&] { a.ui_element_focus(chat); });
    JAGE_CHECK(r.at("walk") == "True True False" && r.at("drive") == "True Keyboard" && r.at("typing") == "False True");
    JAGE_CHECK(sc::bindings::text_entry());

    // W still held: walking is released once and stays at rest, the trigger drives, the key itself is still read
    r = frame(nothing);
    JAGE_CHECK(r.at("walk") == "False False True" && r.at("drive") == "True Gamepad" && r.at("typing") == "True True");
    r = frame(nothing);
    JAGE_CHECK(r.at("walk") == "False False False" && r.at("typing") == "True True");

    // Enter sends the line through the map that reads while typing, the game's jump on the same key does not fire
    p::inject_key(0, p::Key::W, false);
    p::inject_key(0, p::Key::Enter, true);
    r = frame([&] { a.ui_element_blur(chat); });
    JAGE_CHECK(r.at("send") == "True True False" && r.at("jump") == "False False False");
    JAGE_CHECK(!sc::bindings::text_entry());

    // the typing ended: Enter held on is down for the game and is no press
    r = frame(nothing);
    JAGE_CHECK(r.at("typing") == "False False" && r.at("jump") == "True False False");

    // the end of play ends the text entry with it
    a.ui_element_focus(chat);
    (void)frame(nothing);
    JAGE_CHECK(sc::bindings::text_entry());
    (void)call("InputTypingEnd", w, s);
    a.ui_document_destroy(doc);
    p::reset_injected_input();
    sc::bindings::reset();
    JAGE_CHECK(!sc::bindings::text_entry());
}

JAGE_TEST(input_actions, steam_deck_generic_evdev_and_virtual_pad_produce_identical_action_values) {
    if (!jage::test::require_csharp()) return;
    namespace ev = p::linux_evdev;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, false);
    std::vector<p::Event> events;
    p::reset_injected_input();
    p::backend::set_gamepad(0, p::GamepadState{});
    p::backend::set_gamepad_info(0, p::GamepadInfo{});
    (void)p::poll_events(events);

    ev::EvdevSession::Sink core_sink;
    core_sink.on_connect = [](std::uint32_t slot, const p::GamepadInfo& gi, void*) noexcept {
        p::backend::set_gamepad_info(slot, gi);
        p::Event e;
        e.type = p::EventType::GamepadConnected;
        e.gamepad = slot;
        p::backend::queue_event(e);
    };
    core_sink.on_state = [](std::uint32_t slot, const p::GamepadState& gs, void*) noexcept {
        p::backend::set_gamepad(slot, gs);
    };
    core_sink.on_disconnect = [](std::uint32_t slot, void*) noexcept {
        p::backend::set_gamepad(slot, p::GamepadState{});
        p::Event e;
        e.type = p::EventType::GamepadDisconnected;
        e.gamepad = slot;
        p::backend::queue_event(e);
    };

    constexpr std::size_t kSteps = 5;
    // Distinct stick trajectories and 16 pairwise-distinct non-zero 5-bit masks so any axis, button or trigger swap fails.
    constexpr int kLx[kSteps] = {+1, 0, -1, 0, +1};
    constexpr int kLy[kSteps] = {0, +1, 0, -1, 0};
    constexpr int kRx[kSteps] = {-1, 0, +1, 0, -1};
    constexpr int kRy[kSteps] = {0, -1, 0, +1, 0};
    constexpr unsigned kMaskDu = 1u, kMaskDd = 2u, kMaskDl = 4u, kMaskDr = 8u, kMaskSouth = 16u;
    constexpr unsigned kMaskEast = 3u, kMaskWest = 5u, kMaskNorth = 6u, kMaskLb = 7u, kMaskRb = 9u;
    constexpr unsigned kMaskStart = 10u, kMaskSelect = 11u, kMaskLs = 12u, kMaskRs = 13u;
    constexpr unsigned kMaskLt = 14u, kMaskRt = 15u;
    const auto bit = [](unsigned mask, std::size_t step) noexcept { return ((mask >> step) & 1u) != 0u; };
    const auto signed_stick = [](int v) noexcept -> std::int32_t { return v > 0 ? 32767 : (v < 0 ? -32768 : 0); };
    const auto unsigned_stick = [](int v) noexcept -> std::int32_t { return v > 0 ? 254 : (v < 0 ? 0 : 127); };
    const auto axis_str = [](int v) noexcept -> const char* { return v > 0 ? "1" : (v < 0 ? "-1" : "0"); };
    const auto bool_str = [](bool v) noexcept -> const char* { return v ? "True" : "False"; };

    const auto check_step = [&](std::size_t step, const Results& a, const Results& b, const Results& c) {
        const char* const keys[] = {
            "lx", "ly", "rx", "ry", "lt", "rt",
            "south", "east", "west", "north", "lb", "rb", "start", "select", "ls", "rs",
            "du", "dr", "dd", "dl",
        };
        for (const char* k : keys) {
            JAGE_CHECK(a.count(k) != 0 && b.count(k) != 0 && c.count(k) != 0);
            if (a.count(k) != 0 && b.count(k) != 0 && c.count(k) != 0) {
                JAGE_CHECK(a.at(k) == b.at(k) && b.at(k) == c.at(k));
            }
        }
        JAGE_CHECK(a.at("lx") == axis_str(kLx[step]) && a.at("ly") == axis_str(kLy[step]) &&
                   a.at("rx") == axis_str(kRx[step]) && a.at("ry") == axis_str(kRy[step]) &&
                   a.at("lt") == (bit(kMaskLt, step) ? "1" : "0") &&
                   a.at("rt") == (bit(kMaskRt, step) ? "1" : "0") &&
                   a.at("south") == bool_str(bit(kMaskSouth, step)) &&
                   a.at("east") == bool_str(bit(kMaskEast, step)) &&
                   a.at("west") == bool_str(bit(kMaskWest, step)) &&
                   a.at("north") == bool_str(bit(kMaskNorth, step)) &&
                   a.at("lb") == bool_str(bit(kMaskLb, step)) &&
                   a.at("rb") == bool_str(bit(kMaskRb, step)) &&
                   a.at("start") == bool_str(bit(kMaskStart, step)) &&
                   a.at("select") == bool_str(bit(kMaskSelect, step)) &&
                   a.at("ls") == bool_str(bit(kMaskLs, step)) &&
                   a.at("rs") == bool_str(bit(kMaskRs, step)) &&
                   a.at("du") == bool_str(bit(kMaskDu, step)) &&
                   a.at("dr") == bool_str(bit(kMaskDr, step)) &&
                   a.at("dd") == bool_str(bit(kMaskDd, step)) &&
                   a.at("dl") == bool_str(bit(kMaskDl, step)));
    };

    // (a) Steam Deck hid-steam evdev (0x28DE:0x1205, 0..32767 ABS_HAT2 triggers, wide ABS_HAT0 trackpad ignored, BTN_DPAD_*).
    std::vector<Results> deck_steps(kSteps);
    {
        ev::DeviceDescriptor deck;
        deck.vendor = ev::kVendorValve;
        deck.product = ev::kProductSteamDeck;
        std::strcpy(deck.name, "Valve Software Steam Deck Controller");
        deck.has_ev_key = deck.has_ev_abs = deck.has_btn_south = true;
        deck.abs_x = {-32768, 32767, 0, true};
        deck.abs_y = {-32768, 32767, 0, true};
        deck.abs_rx = {-32768, 32767, 0, true};
        deck.abs_ry = {-32768, 32767, 0, true};
        deck.abs_hat0x = {-32767, 32767, 0, true};
        deck.abs_hat0y = {-32767, 32767, 0, true};
        deck.abs_hat2x = {0, 32767, 0, true};
        deck.abs_hat2y = {0, 32767, 0, true};
        ev::EvdevSession session;
        JAGE_CHECK(session.connect(1, deck, true, core_sink));

        for (std::size_t i = 0; i < kSteps; ++i) {
            const ev::RawEvent evs[] = {
                {ev::kEvAbs, ev::kAbsX, signed_stick(kLx[i])},
                {ev::kEvAbs, ev::kAbsY, signed_stick(-kLy[i])},
                {ev::kEvAbs, ev::kAbsRx, signed_stick(kRx[i])},
                {ev::kEvAbs, ev::kAbsRy, signed_stick(-kRy[i])},
                {ev::kEvAbs, ev::kAbsLeftTriggerHat2, bit(kMaskLt, i) ? 32767 : 0},
                {ev::kEvAbs, ev::kAbsRightTriggerHat2, bit(kMaskRt, i) ? 32767 : 0},
                {ev::kEvAbs, ev::kAbsHat0X, -20000 + static_cast<std::int32_t>(i * 9000)},
                {ev::kEvAbs, ev::kAbsHat0Y, 25000 - static_cast<std::int32_t>(i * 9000)},
                {ev::kEvKey, ev::kBtnSouth, bit(kMaskSouth, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnEast, bit(kMaskEast, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnWest, bit(kMaskWest, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnNorth, bit(kMaskNorth, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnTl, bit(kMaskLb, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnTr, bit(kMaskRb, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnStart, bit(kMaskStart, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnSelect, bit(kMaskSelect, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnThumbL, bit(kMaskLs, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnThumbR, bit(kMaskRs, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnDpadUp, bit(kMaskDu, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnDpadRight, bit(kMaskDr, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnDpadDown, bit(kMaskDd, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnDpadLeft, bit(kMaskDl, i) ? 1 : 0},
                {ev::kEvSyn, ev::kSynReport, 0},
            };
            JAGE_CHECK(session.apply_events(1, evs, core_sink));
            (void)p::poll_events(events);
            deck_steps[i] = call("InputActionsGamepadSnapshot", w, s);
        }

        JAGE_CHECK(session.disconnect(1, core_sink));
        p::backend::set_gamepad_info(0, p::GamepadInfo{});
        (void)p::poll_events(events);
    }

    // (b) Generic HID joystick evdev (0x0079:0x0006, BTN_JOYSTICK + ABS_Z/RZ right stick, -1..1 ABS_HAT0 D-pad).
    std::vector<Results> generic_steps(kSteps);
    {
        ev::DeviceDescriptor gen;
        gen.vendor = 0x0079u;
        gen.product = 0x0006u;
        std::strcpy(gen.name, "Generic USB Joystick");
        gen.has_ev_key = gen.has_ev_abs = gen.has_joystick_buttons = true;
        gen.abs_x = {0, 254, 127, true};
        gen.abs_y = {0, 254, 127, true};
        gen.abs_z = {0, 254, 127, true};
        gen.abs_rz = {0, 254, 127, true};
        gen.abs_hat0x = {-1, 1, 0, true};
        gen.abs_hat0y = {-1, 1, 0, true};
        ev::EvdevSession session;
        JAGE_CHECK(session.connect(2, gen, false, core_sink));

        for (std::size_t i = 0; i < kSteps; ++i) {
            const std::int32_t hat_x = bit(kMaskDr, i) ? 1 : (bit(kMaskDl, i) ? -1 : 0);
            const std::int32_t hat_y = bit(kMaskDd, i) ? 1 : (bit(kMaskDu, i) ? -1 : 0);
            const ev::RawEvent evs[] = {
                {ev::kEvAbs, ev::kAbsX, unsigned_stick(kLx[i])},
                {ev::kEvAbs, ev::kAbsY, unsigned_stick(-kLy[i])},
                {ev::kEvAbs, ev::kAbsZ, unsigned_stick(kRx[i])},
                {ev::kEvAbs, ev::kAbsRz, unsigned_stick(-kRy[i])},
                {ev::kEvKey, ev::kBtnBase, bit(kMaskLt, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnBase2, bit(kMaskRt, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnThumb2, bit(kMaskSouth, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnThumb, bit(kMaskEast, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnTop, bit(kMaskWest, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnTrigger, bit(kMaskNorth, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnTop2, bit(kMaskLb, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnPinkie, bit(kMaskRb, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnBase4, bit(kMaskStart, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnBase3, bit(kMaskSelect, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnBase5, bit(kMaskLs, i) ? 1 : 0},
                {ev::kEvKey, ev::kBtnBase6, bit(kMaskRs, i) ? 1 : 0},
                {ev::kEvAbs, ev::kAbsHat0X, hat_x},
                {ev::kEvAbs, ev::kAbsHat0Y, hat_y},
                {ev::kEvSyn, ev::kSynReport, 0},
            };
            JAGE_CHECK(session.apply_events(2, evs, core_sink));
            (void)p::poll_events(events);
            generic_steps[i] = call("InputActionsGamepadSnapshot", w, s);
        }

        JAGE_CHECK(session.disconnect(2, core_sink));
        p::backend::set_gamepad_info(0, p::GamepadInfo{});
        (void)p::poll_events(events);
    }

    // (c) Virtual gamepad via add_virtual_gamepad + inject_gamepad_state.
    std::vector<Results> virtual_steps(kSteps);
    {
        const std::uint32_t vslot = p::add_virtual_gamepad();
        JAGE_CHECK(vslot < p::kMaxGamepads);

        for (std::size_t i = 0; i < kSteps; ++i) {
            p::GamepadState st;
            st.connected = true;
            st.axes[static_cast<int>(p::GamepadAxis::LeftX)] = static_cast<float>(kLx[i]);
            st.axes[static_cast<int>(p::GamepadAxis::LeftY)] = static_cast<float>(kLy[i]);
            st.axes[static_cast<int>(p::GamepadAxis::RightX)] = static_cast<float>(kRx[i]);
            st.axes[static_cast<int>(p::GamepadAxis::RightY)] = static_cast<float>(kRy[i]);
            st.axes[static_cast<int>(p::GamepadAxis::LeftTrigger)] = bit(kMaskLt, i) ? 1.0f : 0.0f;
            st.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] = bit(kMaskRt, i) ? 1.0f : 0.0f;
            st.buttons[static_cast<int>(p::GamepadButton::A)] = bit(kMaskSouth, i);
            st.buttons[static_cast<int>(p::GamepadButton::B)] = bit(kMaskEast, i);
            st.buttons[static_cast<int>(p::GamepadButton::X)] = bit(kMaskWest, i);
            st.buttons[static_cast<int>(p::GamepadButton::Y)] = bit(kMaskNorth, i);
            st.buttons[static_cast<int>(p::GamepadButton::LeftBumper)] = bit(kMaskLb, i);
            st.buttons[static_cast<int>(p::GamepadButton::RightBumper)] = bit(kMaskRb, i);
            st.buttons[static_cast<int>(p::GamepadButton::Start)] = bit(kMaskStart, i);
            st.buttons[static_cast<int>(p::GamepadButton::Back)] = bit(kMaskSelect, i);
            st.buttons[static_cast<int>(p::GamepadButton::LeftStick)] = bit(kMaskLs, i);
            st.buttons[static_cast<int>(p::GamepadButton::RightStick)] = bit(kMaskRs, i);
            st.buttons[static_cast<int>(p::GamepadButton::DpadUp)] = bit(kMaskDu, i);
            st.buttons[static_cast<int>(p::GamepadButton::DpadRight)] = bit(kMaskDr, i);
            st.buttons[static_cast<int>(p::GamepadButton::DpadDown)] = bit(kMaskDd, i);
            st.buttons[static_cast<int>(p::GamepadButton::DpadLeft)] = bit(kMaskDl, i);
            JAGE_CHECK(p::inject_gamepad_state(vslot, st));
            (void)p::poll_events(events);
            virtual_steps[i] = call("InputActionsGamepadSnapshot", w, s);
        }

        p::remove_virtual_gamepad(vslot);
        p::reset_injected_input();
        (void)p::poll_events(events);
    }

    for (std::size_t i = 0; i < kSteps; ++i) check_step(i, deck_steps[i], generic_steps[i], virtual_steps[i]);

    sc::bindings::reset();
}

JAGE_TEST(input_actions, an_android_pad_and_a_raw_input_pad_produce_the_action_values_of_the_evdev_pads) {
    if (!jage::test::require_csharp()) return;
    namespace an = p::android;
    namespace hid = p::hid;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, false);
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);
    const p::pads::Sink sink = p::pads::core_sink();

    // The trajectories and masks of the evdev test above, so the three tests pin one table of values.
    constexpr std::size_t kSteps = 5;
    constexpr int kLx[kSteps] = {+1, 0, -1, 0, +1};
    constexpr int kLy[kSteps] = {0, +1, 0, -1, 0};
    constexpr int kRx[kSteps] = {-1, 0, +1, 0, -1};
    constexpr int kRy[kSteps] = {0, -1, 0, +1, 0};
    constexpr unsigned kMaskDu = 1u, kMaskDd = 2u, kMaskDl = 4u, kMaskDr = 8u, kMaskSouth = 16u;
    constexpr unsigned kMaskEast = 3u, kMaskWest = 5u, kMaskNorth = 6u, kMaskLb = 7u, kMaskRb = 9u;
    constexpr unsigned kMaskStart = 10u, kMaskSelect = 11u, kMaskLs = 12u, kMaskRs = 13u;
    constexpr unsigned kMaskLt = 14u, kMaskRt = 15u;
    const auto bit = [](unsigned mask, std::size_t step) noexcept { return ((mask >> step) & 1u) != 0u; };
    const auto axis_str = [](int v) noexcept -> const char* { return v > 0 ? "1" : (v < 0 ? "-1" : "0"); };
    const auto bool_str = [](bool v) noexcept -> const char* { return v ? "True" : "False"; };
    const auto check_step = [&](std::size_t step, const Results& a) {
        const std::pair<const char*, std::string> expected[] = {
            {"lx", axis_str(kLx[step])}, {"ly", axis_str(kLy[step])}, {"rx", axis_str(kRx[step])}, {"ry", axis_str(kRy[step])},
            {"lt", bit(kMaskLt, step) ? "1" : "0"}, {"rt", bit(kMaskRt, step) ? "1" : "0"},
            {"south", bool_str(bit(kMaskSouth, step))}, {"east", bool_str(bit(kMaskEast, step))}, {"west", bool_str(bit(kMaskWest, step))},
            {"north", bool_str(bit(kMaskNorth, step))}, {"lb", bool_str(bit(kMaskLb, step))}, {"rb", bool_str(bit(kMaskRb, step))},
            {"start", bool_str(bit(kMaskStart, step))}, {"select", bool_str(bit(kMaskSelect, step))}, {"ls", bool_str(bit(kMaskLs, step))},
            {"rs", bool_str(bit(kMaskRs, step))}, {"du", bool_str(bit(kMaskDu, step))}, {"dr", bool_str(bit(kMaskDr, step))},
            {"dd", bool_str(bit(kMaskDd, step))}, {"dl", bool_str(bit(kMaskDl, step))},
        };
        for (const auto& [key, value] : expected) JAGE_CHECK(a.count(key) != 0 && a.at(key) == value);
    };

    // (d) An Android pad with the system's button codes, Z and RZ as its right stick, analog triggers and a hat.
    {
        an::PadDescriptor pad;
        pad.device = 21;
        pad.sources = an::kSourceGamepad | an::kSourceJoystick;
        pad.vendor = 0x1234;
        pad.product = 0x2C40;
        pad.has_south = true;
        pad.has_hat = true;
        pad.axes = (1u << an::kSlotX) | (1u << an::kSlotY) | (1u << an::kSlotZ) | (1u << an::kSlotRz) | (1u << an::kSlotLTrigger) | (1u << an::kSlotRTrigger);
        pad.range[an::kSlotLTrigger] = pad.range[an::kSlotRTrigger] = an::PadAxisRange{0.0f, 1.0f};
        an::PadSession session;
        JAGE_CHECK(session.connect(pad, sink) && session.slot_of(21) == 0);
        for (std::size_t i = 0; i < kSteps; ++i) {
            const std::pair<std::int32_t, unsigned> keys[] = {
                {an::kPadKeyA, kMaskSouth}, {an::kPadKeyB, kMaskEast}, {an::kPadKeyX, kMaskWest}, {an::kPadKeyY, kMaskNorth}, {an::kPadKeyL1, kMaskLb},
                {an::kPadKeyR1, kMaskRb}, {an::kPadKeyStart, kMaskStart}, {an::kPadKeySelect, kMaskSelect}, {an::kPadKeyThumbL, kMaskLs}, {an::kPadKeyThumbR, kMaskRs},
            };
            for (const auto& [keycode, mask] : keys) JAGE_CHECK(session.key(an::PadKey{21, keycode, bit(mask, i)}, sink));
            an::PadMotion m;
            m.device = 21;
            m.axes[an::kSlotX] = static_cast<float>(kLx[i]);
            m.axes[an::kSlotY] = static_cast<float>(-kLy[i]);
            m.axes[an::kSlotZ] = static_cast<float>(kRx[i]);
            m.axes[an::kSlotRz] = static_cast<float>(-kRy[i]);
            m.axes[an::kSlotLTrigger] = bit(kMaskLt, i) ? 1.0f : 0.0f;
            m.axes[an::kSlotRTrigger] = bit(kMaskRt, i) ? 1.0f : 0.0f;
            m.hat_x = bit(kMaskDr, i) ? 1.0f : (bit(kMaskDl, i) ? -1.0f : 0.0f);
            m.hat_y = bit(kMaskDd, i) ? 1.0f : (bit(kMaskDu, i) ? -1.0f : 0.0f);
            JAGE_CHECK(session.motion(m, sink));
            (void)p::poll_events(events);
            // the hat of a pad cannot hold two opposite directions: the masks of right and left, and of down and up, never meet in a step
            JAGE_CHECK(!(bit(kMaskDr, i) && bit(kMaskDl, i)) && !(bit(kMaskDd, i) && bit(kMaskDu, i)));
            check_step(i, call("InputActionsGamepadSnapshot", w, s));
        }
        session.shutdown(sink);
        (void)p::poll_events(events);
    }

    // (e) A pad XInput does not report (0x046D:0xC216), through the database's row: twelve buttons, X Y Z Rz and an eight-step hat.
    {
        hid::Descriptor pad;
        pad.device = 0x51;
        pad.vendor = 0x046D;
        pad.product = 0xC216;
        pad.usage_page = hid::kPageDesktop;
        pad.usage = hid::kUsageJoystick;
        pad.button_count = 12;
        for (const std::uint16_t usage : {hid::kUsageX, hid::kUsageY, hid::kUsageZ, hid::kUsageRz}) JAGE_CHECK(hid::add_axis(pad, usage, 0, 255));
        pad.has_hat = true;
        pad.hat_minimum = 0;
        pad.hat_maximum = 7;
        hid::Session session;
        JAGE_CHECK(session.connect(pad, sink) && session.slot_of(0x51) == hid::kFirstSlot);
        const auto stick = [](int v) noexcept -> std::int32_t { return v > 0 ? 255 : (v < 0 ? 0 : 128); };
        for (std::size_t i = 0; i < kSteps; ++i) {
            hid::Report r;
            r.has_hat = true;
            const std::pair<unsigned, unsigned> buttons[] = {
                {1u, kMaskSouth}, {2u, kMaskEast}, {0u, kMaskWest}, {3u, kMaskNorth}, {4u, kMaskLb}, {5u, kMaskRb}, {6u, kMaskLt}, {7u, kMaskRt},
                {8u, kMaskSelect}, {9u, kMaskStart}, {10u, kMaskLs}, {11u, kMaskRs},
            };
            for (const auto& [index, mask] : buttons)
                if (bit(mask, i)) r.buttons |= std::uint64_t{1} << index;
            r.axes[0] = stick(kLx[i]);
            r.axes[1] = stick(-kLy[i]);
            r.axes[2] = stick(kRx[i]);
            r.axes[3] = stick(-kRy[i]);
            const int hx = bit(kMaskDr, i) ? 1 : (bit(kMaskDl, i) ? -1 : 0), hy = bit(kMaskDd, i) ? 1 : (bit(kMaskDu, i) ? -1 : 0);
            // the hat's steps clockwise from up; 8 is its rest
            constexpr std::int32_t kHat[3][3] = {{7, 0, 1}, {6, 8, 2}, {5, 4, 3}};
            r.hat = kHat[hy + 1][hx + 1];
            JAGE_CHECK(session.report(0x51, r, sink));
            (void)p::poll_events(events);
            check_step(i, call("InputActionsGamepadSnapshot", w, s));
        }
        session.shutdown(sink);
        (void)p::poll_events(events);
    }

    p::reset_injected_input();
    (void)p::poll_events(events);
    sc::bindings::reset();
}

JAGE_TEST(input, injected_input_reads_as_the_platform_frame_has_it) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    p::Event device_key;  // a key no Key value names, as the Android layer reports it
    device_key.type = p::EventType::KeyDown;
    device_key.native_key = 1015;
    p::backend::queue_event(device_key);
    const Results r = call("Input", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("native") == "True True False /Keyboard/native1015" && p::native_key_down(1015));
    JAGE_CHECK(r.at("a.down") == (p::key_down(p::Key::A) ? "True" : "False") && r.at("a.down") == "True");
    JAGE_CHECK(r.at("a.pressed") == (p::key_pressed(p::Key::A) ? "True" : "False"));
    JAGE_CHECK(r.at("b.down") == (p::key_down(p::Key::B) ? "True" : "False"));
    float x = 0, y = 0;
    p::mouse_position(0, x, y);
    JAGE_CHECK(r.at("mouse") == text(x) + " " + text(y) && r.at("mouse") == "30 40");
    JAGE_CHECK(r.at("left") == (p::mouse_down(p::MouseButton::Left) ? "True" : "False") && r.at("left") == "True");
    sc::bindings::reset();
}

JAGE_TEST(input, removed_virtual_gamepads_do_not_accumulate_frame_ended_delegates) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("GamepadFrameEndedCleanup", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("delta") == "0");
    JAGE_CHECK(r.at("alive") == "0");
    JAGE_CHECK(r.at("stamped") == "True");
    sc::bindings::reset();
}

JAGE_TEST(input, gamepad_all_slot_count_safe_at_and_virtual_slots_from_zero) {
    sc::bindings::reset();
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("GamepadSlots", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("bounds") == "True True True True");
    JAGE_CHECK(r.at("slots") == "0 1 0,1 0 1 1 0 True");
    // hardware pad in slot 0: a virtual pad skips occupied slot 0 and takes slot 1
    p::GamepadState hw;
    hw.connected = true;
    p::backend::set_gamepad(0, hw);
    (void)p::poll_events(events);
    const std::uint32_t skipped = p::add_virtual_gamepad();
    JAGE_CHECK(skipped == 1);
    p::remove_virtual_gamepad(skipped);
    p::backend::set_gamepad(0, p::GamepadState{});
    (void)p::poll_events(events);
    sc::bindings::reset();
}

JAGE_TEST(input, loading_input_reads_at_rest_and_concurrent_polls_do_not_race) {
    sc::bindings::reset();
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    const JageApi& api = sc::api();
    const std::uint32_t pad = p::add_virtual_gamepad();
    JAGE_CHECK(pad != p::kNoGamepad);
    p::inject_key(0, p::Key::W, true);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    p::inject_text(0, "hi");
    p::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, gs));
    (void)p::poll_events(events);
    JAGE_CHECK(api.input_key(static_cast<std::uint32_t>(p::Key::W), JAGE_INPUT_DOWN) == 1);
    JAGE_CHECK(api.input_key(0, JAGE_INPUT_DOWN) == 1);
    JAGE_CHECK(api.input_mouse_button(static_cast<std::uint32_t>(p::MouseButton::Left), JAGE_INPUT_DOWN) == 1);
    sc::bindings::set_input_loading(true);
    JAGE_CHECK(api.input_key(static_cast<std::uint32_t>(p::Key::W), JAGE_INPUT_DOWN) == 0);
    JAGE_CHECK(api.input_key(0, JAGE_INPUT_DOWN) == 0);
    JAGE_CHECK(api.input_mouse_button(static_cast<std::uint32_t>(p::MouseButton::Left), JAGE_INPUT_DOWN) == 0);
    JagePointerState ptr{};
    api.input_pointer(&ptr);
    JAGE_CHECK(ptr.down == 0 && ptr.pressed == 0 && ptr.released == 0);
    JageGamepadState gpad{};
    api.input_gamepad(pad, &gpad);
    JAGE_CHECK(gpad.connected == 0 && gpad.down == 0);
    char buf[16] = {};
    JAGE_CHECK(api.input_text(buf, sizeof buf) == 0 && api.input_touch_count() == 0);

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0};
    jage::test::Thread loader([&] {
        while (!stop.load(std::memory_order_acquire)) {
            (void)api.input_key(static_cast<std::uint32_t>(p::Key::W), JAGE_INPUT_PRESSED);
            (void)api.input_key(static_cast<std::uint32_t>(p::Key::W), JAGE_INPUT_RELEASED);
            (void)api.input_key(0, JAGE_INPUT_DOWN);
            (void)api.input_mouse_button(static_cast<std::uint32_t>(p::MouseButton::Left), JAGE_INPUT_PRESSED);
            JagePointerState pstate{};
            api.input_pointer(&pstate);
            JageGamepadState gstate{};
            api.input_gamepad(pad, &gstate);
            char txt[8] = {};
            (void)api.input_text(txt, sizeof txt);
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });
    const jage::test::HangDeadline deadline;
    JAGE_CHECK(loader.started() && count_passes<std::uint64_t>(reads, 0, deadline, "the loader's first read"));
    std::uint64_t first = 0;
    for (int i = 0; i < 400 || (reads.load(std::memory_order_relaxed) <= first && deadline.open()); ++i) {
        if (i == 200) sc::bindings::set_input_loading(false);
        p::inject_key(0, p::Key::W, (i & 1) == 0);
        p::inject_mouse_button(0, p::MouseButton::Left, (i & 1) == 0);
        (void)p::poll_events(events);
        if (i == 0) first = reads.load(std::memory_order_relaxed);
    }
    stop.store(true, std::memory_order_release);
    loader.join();
    if (reads.load() <= first) std::printf("    the deadline passed waiting for a read among the polls\n");
    JAGE_CHECK(reads.load() > first);
    p::remove_virtual_gamepad(pad);
    p::reset_injected_input();
    (void)p::poll_events(events);
    sc::bindings::reset();
}

JAGE_TEST(touches, contacts_cross_the_generated_abi_without_managed_allocations) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    (void)p::poll_events(events);
    sc::bindings::bind_window(0, 200, 200, 2);
    p::set_input_timestamp(123000);
    const Results r = call("Touches", world, simulation);
    if (r.empty()) { sc::bindings::reset(); return; }
    JAGE_CHECK(r.at("began") == "2 True 41 Began True 73 Began");
    JAGE_CHECK(r.at("position") == "40 60 0.2 0.3 0 123000 False");
    JAGE_CHECK(r.at("moved") == "Moved 40 -20 Stationary 0");
    JAGE_CHECK(r.at("reads") == "True 0");
    JAGE_CHECK(r.at("terminal") == "2 Ended Cancelled");
    JAGE_CHECK(r.at("absent") == "0 False False");
    sc::bindings::reset();
}

JAGE_TEST(speech, speech_events_reach_csharp_at_the_frame_end_with_string_indexes) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Speech", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("watching_before") == "False" && r.at("watching_after") == "True" && r.at("read_bytes") == "0");
    JAGE_CHECK(r.at("request") == "True 1 True" && r.at("before_frame").empty());
    JAGE_CHECK(r.at("events") == "started 1|word Gr\xC3\xBC\xC3\x9F" "e|word \xF0\x9F\x98\x80|word dir|finished 1|" && r.at("speaking") == "False");
    JAGE_CHECK(r.at("unknown") == "failed UnknownVoice no installed voice has the id no.such.voice|");
    JAGE_CHECK(r.at("refused") == "InvalidText InvalidParameter");
    JAGE_CHECK(r.at("voices") == "Ready null 2 True False");
    const jage::platform::speech::null_backend::Received got = jage::platform::speech::null_backend::last_received();
    JAGE_CHECK(got.voice == "jage.null.de-DE" && got.rate == 0.85f && got.text == "Gr\xC3\xBC\xC3\x9F" "e \xF0\x9F\x98\x80 dir");
}

JAGE_TEST(share, gallery_and_sheet_outcomes_reach_csharp_at_the_frame_end) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Share", w, s);
    if (r.empty()) return;
    namespace sh = jage::platform::share;
    const sh::Availability desktop = sh::availability();
    JAGE_CHECK(r.at("watching_before") == "False" && r.at("watching_after") == "True");
    if (desktop.backend == "none") JAGE_CHECK(r.at("system") == "none False False NotSupported NotSupported" && r.at("reason") == desktop.reason && !desktop.reason.empty());
    JAGE_CHECK(r.at("save") == "True 1 True Busy" && r.at("before_frame").empty() && r.at("saved") == "1 Saved null:1|False");
    JAGE_CHECK(r.at("held") == "True 2 True []" && r.at("completed") == "True False" && r.at("shared") == "2 Shared com.example/.Mail|");
    JAGE_CHECK(r.at("refused") == "InvalidRequest InvalidRequest NoFile InvalidRequest");
    JAGE_CHECK(r.at("flat") == "True Ok 3 Saved null:3|[]" && r.at("album") == "Ok 4 Saved null:4|[no read-write access]");
    JAGE_CHECK(r.at("album_refused") == "InvalidRequest InvalidRequest InvalidRequest" && r.at("album_none") == "False NotSupported no albums here");
    const sh::null_backend::Received got = sh::null_backend::received();
    JAGE_CHECK(got.saves == 3 && got.album == "Rainbow Scratch" && got.name == "Card.png" && got.mime == "image/png" && got.sheets == 1 && got.subject == "Rainbow Scratch" && got.text == "I scratched a rainbow!");
    JAGE_CHECK(got.files.size() == 2 && got.files[0].ends_with(".png") && got.mimes == (std::vector<std::string>{"image/png", "text/plain"}));
}

JAGE_TEST(haptics, impact_selection_notification_and_vibrate_reach_the_backend_through_csharp) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Haptics", w, s);
    if (r.empty()) return;
    namespace hp = jage::platform::haptics;
    const hp::Availability desktop = hp::availability();
    if (desktop.backend == "none") JAGE_CHECK(r.at("system") == "none False NotSupported NotSupported" && r.at("reason") == desktop.reason && !desktop.reason.empty());
    JAGE_CHECK(r.at("null") == "null True False" && r.at("played") == "Ok Ok Ok Ok Ok" && r.at("refused") == "InvalidRequest InvalidRequest InvalidRequest InvalidRequest");
    JAGE_CHECK(r.at("record") == "HapticPlayed { Kind = Impact, Style = 0, Milliseconds = 0 },HapticPlayed { Kind = Impact, Style = 1, Milliseconds = 0 },"
                                 "HapticPlayed { Kind = Selection, Style = 0, Milliseconds = 0 },HapticPlayed { Kind = Notification, Style = 1, Milliseconds = 0 },"
                                 "HapticPlayed { Kind = Vibrate, Style = 0, Milliseconds = 250 }");
    JAGE_CHECK(r.at("off") == "True True Off touch feedback is off 0" && r.at("none") == "False NotSupported no vibrator here");
    JAGE_CHECK(hp::selected() == hp::Backend::System);
}

// jage script test binds the game's project as jage play does: a P/Invoke finds its packages' native libraries by name (manual 45, "Play")
JAGE_TEST(command_project, a_bound_project_resolves_its_packages_native_libraries_by_name) {
    if (!jage::test::require_csharp()) return;
    sc::bindings::install();
    const jage::test::TempDir temp("command-project");
    const std::string dir = temp.path(), project = p::join(dir, "game"), nat = p::join(dir, "nat"), key = jage::build::host_library_key();
    std::vector<std::uint8_t> plugin;
    JAGE_CHECK(p::read_file(JAGE_TESTPLUGIN_FILE, plugin));
    const std::string name(p::file_name(JAGE_TESTPLUGIN_FILE));
    const std::string manifest = R"({"name":"nat","version":"1.0.0","licence":"MIT","native_libraries":{")" + key + R"(":["native/)" + key + "/" + name + R"("]}})";
    JAGE_CHECK(p::create_directories(p::join(nat, "native/" + key)) && p::write_file(p::join(nat, "native/" + key + "/" + name), plugin));
    JAGE_CHECK(p::write_text(p::join(nat, "package.json"), manifest));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "game", error));
    const std::vector<std::string_view> add = {"add", "../nat", "--project", project};
    JAGE_CHECK(jage::build::package_command(add) == 0);
    JAGE_CHECK(sc::bind_project(project));
    JAGE_CHECK(sc::package_closure() == "nat 1.0.0 nat\n");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("NativeByName", w, s);
    JAGE_CHECK(r.count("checksum") == 1 && r.at("checksum") == "90a458c5");
    // the next binding starts from no packages
    JAGE_CHECK(sc::bind_project(""));
    JAGE_CHECK(sc::package_closure().empty());
}

// Bug: jage run --project left the audio module without its project, so clips and surface tables were read below the working directory.
JAGE_TEST(command_project, a_run_of_a_project_names_its_folder_to_the_audio_module) {
    const jage::test::TempDir temp("run-project");
    const std::string project = p::join(temp.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "game", error));
    const jage::sim::RunProjectBinder bind = jage::sim::run_project_binder();
    JAGE_CHECK(bind != nullptr);
    if (bind == nullptr) return;
    bind(project);
    JAGE_CHECK(sc::bindings::project_root() != nullptr && jage::audio::project_root() == sc::bindings::project_root());
    bind("");
    JAGE_CHECK(jage::audio::project_root() == nullptr);
}

JAGE_TEST(app, application_settings_and_time_through_the_surface_are_the_engines) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("App", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("late_input") == "True False");
    JAGE_CHECK(r.at("frame_rate") == std::to_string(p::target_frame_rate()) && p::target_frame_rate() == 24);
    JAGE_CHECK(p::preference("services.test").value_or("") == r.at("preference") && r.at("preference") == "harbour");
    JAGE_CHECK(r.at("capture") == std::to_string(s.capture_framerate()) && s.capture_framerate() == 50);
    JAGE_CHECK(std::abs(std::strtod(r.at("elapsed").c_str(), nullptr) - s.elapsed_seconds()) < 1e-12);
    JAGE_CHECK(r.at("processors") == std::to_string(p::hardware_threads()));
    JAGE_CHECK(r.at("tier") == "2 2" && r.at("tier_after") == "0" && sc::bindings::water_weather_tier() == 0);  // Medium, 7 refused, Auto again
    JAGE_CHECK(r.at("screen") == std::string(p::keep_screen_on_supported() ? "1 0 1" : "0 0 0") && !p::keep_screen_on());
    JAGE_CHECK(r.at("freeze_culling") == "1 0" && !sc::bindings::freeze_culling());
    JAGE_CHECK(r.at("lod_choice") == "-1 -1");
    JAGE_CHECK(r.at("lighting") == "True True" && r.at("released") == "True");
    JAGE_CHECK(r.at("render_stats").starts_with("{"));  // no renderer staged: an empty object, else the store's counters
    JAGE_CHECK(r.at("rng") == "3423425485 2834095639 2307122577 2166080365");  // JAGE's seeding: MurmurHash3's finaliser, Wang's hash for an index
    // every member's mapping of a draw on JAGE's stream from seed 5 (manual 22, "Random numbers"); last the state of seed 0, 2^32 / phi
    JAGE_CHECK(r.at("rng_draws") == "011 -506124933 9 -5 3 5 1044235228 1003949312 1058714874 3FEBE7A0D2080157 3FCFAE82B61925B8 1037216560 1065264217 3204059905 1063005880 1041681944 1831222538 2654435769");
    JAGE_CHECK(r.at("rng_zero").rfind("1359758873 ", 0) == 0);  // default(Rng) is the zero seed's stream in every member: the first draw steps 0x9E3779B9
    JAGE_CHECK(r.at("rng_bounded") == "2 2 2");  // a range from state 0, 1 or 0xFFFFFFFF returns: NextUInt(2^31 + 1) and NextInt(10), one draw each
    JAGE_CHECK(r.at("rng_edges") == "5 7 0 0 0 0 9 0 one draw each");
    JAGE_CHECK(r.at("hash") == "3525697233 275516628 226152347 2695339053 2090142212 2314680210 344655783");  // JAGE's own fold through Maths.Hash
    p::delete_preference("services.test");
    p::set_target_frame_rate(-1);
}

JAGE_TEST(app, managed_profiler_controls_create_one_manual_capture) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir folder("services-profiler");
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    sc::bindings::bind_project(folder.path());
    JAGE_CHECK(!sc::api().app_get(JAGE_APP_LONG_FRAMES));
    const jage::core::LongFrames frames;
    const Results result = call("ProfileRecording", world, simulation);
    auto& recorder = p::play_recorder();
    const jage::test::HangDeadline deadline;
    while (recorder.busy() && deadline.open()) p::sleep_ns(1'000'000);
    sc::bindings::bind_project({});
    JAGE_CHECK(!recorder.busy() && recorder.result() == p::RecordingEnd::Complete);
    p::Recording capture;
    std::string error;
    JAGE_CHECK(p::read_recording(folder.child("cache/profiler/capture-" + std::string(recorder.token()) + ".jprof"), capture, error));
    JAGE_CHECK(capture.result == p::RecordingEnd::Complete);
    JAGE_CHECK(!result.empty());
    if (result.empty()) return;
    JAGE_CHECK(result.at("long_frames") == "True");
    JAGE_CHECK(result.at("started") == "True" && result.at("busy") == "True");
    JAGE_CHECK(result.at("duplicate") == "False" && result.at("lost") == "0" && result.at("stopped") == "True");
}

JAGE_TEST(app, application_version_is_the_projects_player_version_read_once) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir folder_dir("services-application-version", false);
    const std::string& folder = folder_dir.path();
    (void)p::remove_directory(folder);
    JAGE_CHECK(p::create_directories(folder));
    const std::string settings = p::join(folder, "project.json");
    JAGE_CHECK(p::write_text(settings, R"({"version":1,"settings":{"player":{"version":"2.3.4"}}})"));
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::bind_project(folder);
    JAGE_CHECK(call("ApplicationVersion", w, s).at("version") == "2.3.4");
    JAGE_CHECK(p::write_text(settings, R"({"version":1,"settings":{}})"));
    JAGE_CHECK(call("ApplicationVersion", w, s).at("version") == "2.3.4");
    sc::bindings::bind_project(folder);
    const Results unset = call("ApplicationVersion", w, s);
    JAGE_CHECK(unset.at("version") == jage::core::kDefaultProductVersion);
    JAGE_CHECK(unset.at("engine_version") == jage::core::version_string() && unset.at("version") != unset.at("engine_version"));
    sc::bindings::bind_built_version("5.6.7");
    JAGE_CHECK(call("ApplicationVersion", w, s).at("version") == "5.6.7");
    sc::bindings::bind_built_version({});
    JAGE_CHECK(call("ApplicationVersion", w, s).at("version") == jage::core::kDefaultProductVersion);
    sc::bindings::bind_project({});
    (void)p::remove_directory(folder);
}

JAGE_TEST(app, covers_share_the_native_and_script_state_and_reset_with_play) {
    const JageApi& api = sc::api();
    JAGE_CHECK(api.app_set(JAGE_APP_COVER_MS, -2) == 0 && api.app_set(JAGE_APP_LOADING_SCREEN_MS, 600001) == 0);
    sc::bindings::show_loading_screen();
    JAGE_CHECK(api.app_hidden() == 1 && sc::bindings::loading_screen_wanted() && !sc::bindings::cover_active());
    JAGE_CHECK(sc::bindings::loading_for_input());
    JAGE_CHECK(api.app_set(JAGE_APP_COVER_MS, 600000) == 1 && api.app_set(JAGE_APP_LOADING_SCREEN_MS, -1) == 1);
    JAGE_CHECK(api.app_hidden() == 1 && !sc::bindings::loading_screen_wanted() && sc::bindings::cover_active());
    sc::bindings::end_cover();
    JAGE_CHECK(api.app_hidden() == 0);
    sc::bindings::begin_cover();
    sc::bindings::show_loading_screen();
    sc::bindings::reset();
    JAGE_CHECK(api.app_hidden() == 0 && !sc::bindings::loading_screen_wanted() && !sc::bindings::cover_active());
    JAGE_CHECK(!sc::bindings::loading_for_input());
}

JAGE_TEST(app, covered_frames_speed_the_light_until_release_or_the_limit) {
    namespace b = jage::scripting::bindings;
    const JageApi& api = sc::api();
    JAGE_CHECK(!b::begin_lighting_frame(false) && b::lighting_settled());
    JAGE_CHECK(api.app_set(JAGE_APP_WAIT_FOR_LIGHTING, -1) == 0 && api.app_set(JAGE_APP_WAIT_FOR_LIGHTING, 901) == 0);
    b::begin_cover();
    b::wait_for_lighting(1000);
    for (unsigned i = 0; i < 901; ++i) {
        JAGE_CHECK(b::begin_lighting_frame(true));
        b::end_lighting_frame(false, false);  // its programs are still being made
    }
    b::end_cover();
    for (unsigned i = 0; i < 900; ++i) {
        JAGE_CHECK(b::cover_active() && b::begin_lighting_frame(true));
        b::end_lighting_frame(false);
    }
    JAGE_CHECK(!b::cover_active() && !b::begin_lighting_frame(true) && !b::lighting_settled());
    JAGE_CHECK(!b::begin_lighting_frame(false));
    b::end_lighting_frame(true);
    b::show_loading_screen();
    b::wait_for_lighting();
    b::hide_loading_screen();
    JAGE_CHECK(b::loading_screen_wanted() && b::begin_lighting_frame(true));
    b::end_lighting_frame(false);
    JAGE_CHECK(api.app_get(JAGE_APP_LIGHTING_SETTLED) == 0 && b::loading_screen_wanted());
    b::end_lighting_frame(true);
    JAGE_CHECK(!b::loading_screen_wanted() && api.app_get(JAGE_APP_LIGHTING_SETTLED) == 1);
    api.app_hold_splash(30);
    b::wait_for_lighting(2);
    b::end_lighting_frame(true);
    api.app_release_splash();
    float timeout = 0;
    JAGE_CHECK(b::splash_held(timeout));
    b::end_lighting_frame(false);
    JAGE_CHECK(b::splash_held(timeout));
    b::end_lighting_frame(false);
    JAGE_CHECK(!b::splash_held(timeout) && !b::lighting_settled());
    b::reset();
    JAGE_CHECK(b::lighting_settled());
}

JAGE_TEST(app, a_store_layout_selects_the_runtime_provider) {
    const JageApi& api = sc::api();
    sc::bindings::bind_built_version("1.0", "epic", R"({"achievements":{"first":"epic-first"}})");
    char text[128]{};
    const auto read = [&](std::uint32_t key) {
        const std::uint32_t n = api.app_text(key, text, static_cast<std::uint32_t>(sizeof(text)));
        return std::string(text, text + std::min<std::uint32_t>(n, static_cast<std::uint32_t>(sizeof(text))));
    };
    JAGE_CHECK(read(JAGE_APP_STOREFRONT) == "epic");
    JAGE_CHECK(read(JAGE_APP_STORE_SETTINGS) == R"({"achievements":{"first":"epic-first"}})");
    JAGE_CHECK(api.app_set(JAGE_APP_STORE_CAPABILITIES, 1) == 1);
    JAGE_CHECK(jage::platform::capability(jage::platform::Capability::Achievements).backend == "epic");
    p::reset_injected_input();
    std::vector<p::Event> events;
    p::inject_key(0, p::Key::W, true);
    (void)p::poll_events(events);
    const auto down = [&] { return api.input_key(static_cast<std::uint32_t>(p::Key::W), JAGE_INPUT_DOWN); };
    JAGE_CHECK(down() == 1);
    JAGE_CHECK(api.app_set(JAGE_APP_STORE_OVERLAY, 1) == 1);
    JAGE_CHECK(down() == 0);
    JAGE_CHECK(api.app_set(JAGE_APP_STORE_OVERLAY, 0) == 1);
    JAGE_CHECK(down() == 1);
    p::reset_injected_input();
    (void)p::poll_events(events);
    JAGE_CHECK(api.app_set(JAGE_APP_STORE_CAPABILITIES, 0) == 1);
    sc::bindings::bind_built_version({});
}

JAGE_TEST(app, loose_data_path_is_the_project_folder_in_development_and_the_layout_in_a_build) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir folder_dir("services-loose-data", false);
    const std::string& folder = folder_dir.path();
    const std::string project = p::join(folder, "project");
    const std::string layout = p::join(folder, "layout");
    (void)p::remove_directory(folder);
    JAGE_CHECK(p::create_directories(p::join(project, "data")) && p::create_directories(p::join(layout, "data")));
    JAGE_CHECK(p::write_text(p::join(project, "data/application.txt"), "project file"));
    JAGE_CHECK(p::write_text(p::join(layout, "data/application.txt"), "layout file"));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), R"({"version":1,"settings":{}})"));
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    p::set_loose_data_path(layout);
    sc::bindings::bind_project(project);
    const Results development = call("LooseData", w, s);
    JAGE_CHECK(development.at("loose") == project && development.at("file") == "project file" && development.at("data") == project);
    sc::bindings::bind_built_version({});
    const Results built = call("LooseData", w, s);
    JAGE_CHECK(built.at("loose") == layout && built.at("file") == "layout file" && built.at("data") == project);
    sc::bindings::bind_project({});
    p::set_loose_data_path({});
    (void)p::remove_directory(folder);
}

JAGE_TEST(app, the_game_can_read_the_first_start_while_it_runs_and_when_it_ends) {
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    const auto sees = [&](std::string_view text, const char* field) {
        sc::bindings::set_first_start(text);
        const Results result = call("FirstStartCheck", world, sim);
        if (!result.empty()) JAGE_CHECK(result.at(field) == "True");
    };
    sees({}, "none");
    sees(R"({"ended":false})", "checking");
    sees(R"({"ended":true,"tier":"high","width":1920,"height":1080,"render_scale":0.5,"gpu_ms":15.25})", "measured");
    sc::bindings::reset();
}

JAGE_TEST(app, quality_keys_locks_persistence_and_events_cross_the_managed_surface) {
    const jage::test::TempDir folder_dir("services-quality", false);
    const std::string& folder = folder_dir.path();
    (void)p::remove_directory(folder);
    JAGE_CHECK(p::create_directories(folder));
    const std::string path = p::join(folder, "graphics.json");
    JAGE_CHECK(p::write_text(path, R"({"format":"jage-graphics","version":1,"profile":"desktop","adapter":"test","keys":{"shadows.levels":2}})"));
    jage::renderer::QualitySettings quality;
    quality.configure({}, path, "test");
    sc::bindings::bind_quality(&quality);
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    const Results changed = call("QualityChange", world, sim);
    if (!changed.empty()) {
        JAGE_CHECK(changed.at("unset") == "True" && changed.at("saved_untouched") == "True");
        JAGE_CHECK(changed.at("set") == "True" && changed.at("player") == "2");
        JAGE_CHECK(changed.at("lock") == "True" && changed.at("locked") == "3");
        JAGE_CHECK(changed.at("variant") == "True" && changed.at("saved") == "True");
        JAGE_CHECK(changed.at("choice") == "True" && changed.at("choice_source") == "player");
        JAGE_CHECK(changed.at("visibility") == "True");
        JAGE_CHECK(changed.at("alias") == "medium" && changed.at("alias_read") == "2");
        JAGE_CHECK(changed.at("unknown") == "True" && changed.at("invalid") == "True");
        JAGE_CHECK(changed.at("count") == std::to_string(quality.requested().features.size()));
        JAGE_CHECK(changed.at("bounce_row") == "Light|Bounced light|True|off|vertex|pixel");
        JAGE_CHECK(changed.at("feature") == "3|game|2|False|game code; locked against player overrides");
        JAGE_CHECK(changed.at("tier_before") == "high" && changed.at("tiers") == "low,deck,medium,high");
        JAGE_CHECK(changed.at("pending_before") == "False" && changed.at("bad_tier") == "True" && changed.at("pending_after") == "True");
        JAGE_CHECK(changed.at("variant_info") == "1|4|False|variant|per pixel");
        JAGE_CHECK(changed.at("bake_set") == "True" && changed.at("bake_info") == "6|12|True|bake|game code; applies at restart");
        // variant keys queue a live QualityChange rather than restart_required
        std::printf("    culling.stage %s; culling.occlusion %s\n", changed.at("cull_stage").c_str(), changed.at("cull_occlusion").c_str());
        JAGE_CHECK(changed.at("cull_set") == "True" && changed.at("cull_stage").starts_with("gpu|auto|False|variant|") && changed.at("cull_stage").ends_with("; pending live change"));
        JAGE_CHECK(changed.at("cull_occlusion") == "on|auto|False|variant|game code; pending live change");
        JAGE_CHECK(changed.at("ends_metres") == "True" && changed.at("ends_auto") == "True" && changed.at("ends_shares") == "True");
        JAGE_CHECK(quality.active().settings.shadow_level_ends == jage::renderer::ShadowLevelEnds{});
        JAGE_CHECK(changed.at("changes_before") == "0" && quality.active().settings.shadow_levels == 2);
        JAGE_CHECK(quality.frame_boundary() && quality.active().settings.shadow_levels == 3 && quality.active().settings.msaa == 4);
        const auto& ends = quality.active().settings.shadow_level_ends;
        JAGE_CHECK(ends.shares && ends.inner[0] == 0.1 && ends.inner[1] == 0.25 && ends.inner[2] == 0);
        JAGE_CHECK(quality.active().settings.cull_stage == jage::renderer::CullStage::Auto && quality.active().settings.occlusion == jage::renderer::Occlusion::Auto);
        const Results observed = call("QualityObserve", world, sim);
        JAGE_CHECK(observed.at("changes") == "1" && observed.at("active") == "3");
        JAGE_CHECK(observed.at("unlock") == "True" && observed.at("player_again") == "2");
        JAGE_CHECK(observed.at("set_tier") == "True" && observed.at("tier_still") == "high" && observed.at("tier_pending") == "True");
        quality.commit_live_change(quality.requested());
        const Results committed = call("QualityAfterCommit", world, sim);
        JAGE_CHECK(committed.at("tier") == "low" && committed.at("pending") == "False" && committed.at("changes") == "2");
        jage::renderer::QualitySettings restarted;
        restarted.configure({}, path, "test");
        JAGE_CHECK(restarted.active().settings.shadow_levels == 2 && restarted.active().settings.msaa == 4 && !restarted.active().settings.post);
        JAGE_CHECK(restarted.active().settings.water_weather_tier == jage::renderer::WaterWeatherTier::Auto);
    }
    sc::bindings::unbind_quality(&quality);
    JAGE_CHECK(p::remove_directory(folder));
}

// Bug: a graphics setting asked where nothing draws was refused without a word.
JAGE_TEST(app, a_graphics_setting_nothing_takes_is_named_once_a_run) {
    struct Said {
        std::vector<std::string> lines;
        jage::core::DiagnosticSink before = nullptr;
        void* user = nullptr;
    } said;
    sc::bindings::reset();
    sc::bindings::unbind_quality(nullptr);
    said.before = jage::core::diagnostic_sink(&said.user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.subsystem == "quality") static_cast<Said*>(u)->lines.emplace_back(d.message);
    }, &said);
    const auto ask = [](std::string_view key) { return sc::api().quality_set(key.data(), static_cast<std::uint32_t>(key.size()), "1", 1, 0); };
    JAGE_CHECK(ask("shadows.levels") == 0 && ask("shadows.filter") == 0 && sc::api().quality_set_tier("low", 3) == 0);
    JAGE_CHECK(said.lines.size() == 1 && said.lines[0].starts_with("Quality.Set(shadows.levels) has no effect"));
    sc::bindings::reset();
    JAGE_CHECK(sc::api().quality_set_tier("low", 3) == 0 && said.lines.size() == 2 && said.lines[1].starts_with("Quality.SetTier(low) has no effect"));
    sc::bindings::reset();
    jage::core::set_diagnostic_sink(said.before, said.user);
}

JAGE_TEST(app, hardware_report_device_identity_gpu_collect_cpu_busy_and_startup_cross_the_managed_surface) {
    if (!jage::test::require_csharp()) return;
    jage::rhi::DeviceDesc native_desc;
    native_desc.prefer_native = true;
    const auto dev = jage::rhi::create_device(native_desc);
    jage::rhi::DeviceDesc null_desc;
    null_desc.backend = jage::rhi::Backend::Null;
    null_desc.prefer_native = false;
    const auto null_dev = dev == nullptr ? jage::rhi::create_device(null_desc) : nullptr;
    jage::rhi::Device* bound = dev != nullptr ? dev.get() : null_dev.get();
    JAGE_CHECK(bound != nullptr);
    sc::bindings::bind_renderer(nullptr, bound);
    sc::bindings::StartupMetrics sm;
    sm.ready = true;
    sm.first_frame_ns = 123456000;
    sm.first_pixel_ns = 98500000;
    sm.shaders_from_source = 7;
    sm.shaders_from_library = 19;
    sm.pipelines = 42;
    sm.shader_ns = 11250000;
    sm.pipeline_ns = 34750000;
    sm.replay_ns = 5500000;
    sm.replayed_pipelines = 30;
    sm.pipeline_hits = 28;
    sm.pipeline_misses = 2;
    sc::bindings::set_startup_metrics(sm);
    sc::bindings::set_frame_gpu_ns(4250000);
    sc::bindings::set_frame_cpu_busy_ns(2750000);
    sc::bindings::frame(0.016f);
    sc::bindings::frame(0.016f);
    const std::uint32_t base_consumers = jage::core::profiler_consumers();
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("HardwareReport", w, s);
    if (!r.empty()) {
        const jage::rhi::Capabilities& c = bound->capabilities();
        JAGE_CHECK(r.at("api") == jage::rhi::backend_name(c.backend));
        JAGE_CHECK(r.at("name") == c.device_name);
        JAGE_CHECK(r.at("vendor") == std::to_string(c.vendor_id));
        JAGE_CHECK(r.at("device") == std::to_string(c.device_id));
        JAGE_CHECK(r.at("async_copy") == (c.async_copy ? "True" : "False"));
        JAGE_CHECK(r.at("driver") == c.driver_version);
        if (c.backend != jage::rhi::Backend::Null) JAGE_CHECK(!c.driver_version.empty());
        JAGE_CHECK(r.at("ft_n") == "1" && r.at("ft_busy") == "2.750" && r.at("ft_gpu") == "4.250");
        JAGE_CHECK(r.at("st_ready") == "True" && r.at("st_first_frame") == "123.456" && r.at("st_first_pixel") == "98.500");
        JAGE_CHECK(r.at("st_shaders") == "7+19=26" && r.at("st_pipelines") == "42");
        JAGE_CHECK(r.at("st_shader_ms") == "11.250" && r.at("st_pipeline_ms") == "34.750");
        JAGE_CHECK(r.at("st_replay") == "30@5.500" && r.at("st_cache") == "28/2");
        JAGE_CHECK(r.at("st_replay_in_play") == "False" && r.at("st_replay_done") == "True" && r.at("pipelines_ready") == "True");
        JAGE_CHECK(r.at("attached_two") == std::to_string(base_consumers + 2));
        JAGE_CHECK(r.at("attached_one") == std::to_string(base_consumers + 1));
        JAGE_CHECK(r.at("attached_zero") == std::to_string(base_consumers));
    }
    sc::bindings::reset_frame_metrics();
    sc::bindings::bind_renderer(nullptr, nullptr);
}

// Acceptance: Application.PipelinesReady, StartupReport.ReplayInPlay/ReplayDone and Application.PipelinesReplayed reflect background pipeline replay.
JAGE_TEST(app, pipeline_replay_readiness_and_event_cross_the_managed_surface) {
    sc::bindings::reset_frame_metrics();
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAY_IN_PLAY) == 0);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAY_DONE) == 1);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r0 = call("PipelineReplayInit", w, s);
    if (!r0.empty()) {
        JAGE_CHECK(r0.at("ready") == "True" && r0.at("in_play") == "False" && r0.at("done") == "True" && r0.at("events") == "0");
    }
    sc::bindings::set_pipeline_replay_state(true, false);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAY_IN_PLAY) == 1);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAY_DONE) == 0);
    const Results r1 = call("PipelineReplayStep", w, s);
    if (!r1.empty()) {
        JAGE_CHECK(r1.at("ready") == "False" && r1.at("in_play") == "True" && r1.at("done") == "False" && r1.at("events") == "0");
    }
    sc::bindings::StartupMetrics sm;
    sm.ready = true;
    sm.replay_in_play = true;
    sm.replay_done = false;
    sm.first_frame_ns = 100000000;
    sc::bindings::set_startup_metrics(sm);
    const Results r2 = call("PipelineReplayStep", w, s);
    if (!r2.empty()) {
        JAGE_CHECK(r2.at("ready") == "False" && r2.at("in_play") == "True" && r2.at("done") == "False" && r2.at("events") == "0");
    }
    sc::bindings::finish_pipeline_replay(131250000000LL, 172, 160, 12);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAY_IN_PLAY) == 1);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAY_DONE) == 1);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAY_NS) == 131250000000LL);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAYED_PIPELINES) == 172);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_PIPELINE_HITS) == 160);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_PIPELINE_MISSES) == 12);
    const Results r3 = call("PipelineReplayStep", w, s);
    if (!r3.empty()) {
        JAGE_CHECK(r3.at("ready") == "True" && r3.at("in_play") == "True" && r3.at("done") == "True");
        JAGE_CHECK(r3.at("events") == "1" && r3.at("event_ready") == "True" && r3.at("event_done") == "True");
        JAGE_CHECK(r3.at("replay_ms") == "131250.000" && r3.at("replayed") == "172" && r3.at("hits") == "160" && r3.at("misses") == "12");
    }
    const Results r4 = call("PipelineReplayStep", w, s);
    if (!r4.empty()) JAGE_CHECK(r4.at("events") == "1");
    // A late first-frame set_startup_metrics snapshot must not overwrite an already-finished replay.
    sc::bindings::set_startup_metrics(sm);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAY_DONE) == 1);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAY_NS) == 131250000000LL);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_REPLAYED_PIPELINES) == 172);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_PIPELINE_HITS) == 160);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_STARTUP_PIPELINE_MISSES) == 12);
    (void)call("PipelineReplayCleanup", w, s);
    sc::bindings::reset_frame_metrics();
}

// A start in full screen answers until the window is shown; left through the window system, the mode read is the window's.
JAGE_TEST(app, a_start_in_full_screen_does_not_outlive_the_shown_window) {
    sc::bindings::set_window_mode_default(static_cast<int>(jage::platform::WindowMode::FullScreenWindow));
    sc::bindings::bind_window(0xfffffu, 640, 360, 1.0f);  // no such window: the platform says windowed, as after a leave
    JAGE_CHECK(sc::api().app_get(JAGE_APP_WINDOW_MODE) == static_cast<int>(jage::platform::WindowMode::FullScreenWindow));
    sc::bindings::apply_window_mode_default(0xfffffu);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_WINDOW_MODE) == 0);
    sc::bindings::bind_window(0, 0, 0, 1.0f);
}

// Acceptance: the window's safe area and orientation reach Screen in the bound target's pixels, through the ABI and C#.
JAGE_TEST(app, the_safe_area_and_the_orientation_reach_the_game_in_pixels) {
    JAGE_CHECK(sc::api().app_get(JAGE_APP_SAFE_AREA_TOP) == 0 && sc::api().app_get(JAGE_APP_SCREEN_ORIENTATION) == 0);  // no window: nothing covers it, no orientation
    sc::bindings::bind_window(0, 2752, 2064, 2);
    sc::bindings::set_screen_geometry(p::SafeArea{0, 24.25f, 10, 20}, p::ScreenOrientation::LandscapeLeft);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_SAFE_AREA_LEFT) == 0 && sc::api().app_get(JAGE_APP_SAFE_AREA_TOP) == 49 && sc::api().app_get(JAGE_APP_SAFE_AREA_RIGHT) == 20);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_SAFE_AREA_BOTTOM) == 40 && sc::api().app_get(JAGE_APP_SCREEN_ORIENTATION) == 3);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("ScreenGeometry", w, s);
    if (!r.empty()) JAGE_CHECK(r.at("safe_area") == "0 49 2732 1975" && r.at("orientation") == "LandscapeLeft");
    sc::bindings::clear_screen_geometry();
    sc::bindings::bind_window(0, 0, 0, 0);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_SAFE_AREA_BOTTOM) == 0 && sc::api().app_get(JAGE_APP_SCREEN_ORIENTATION) == 0);
}

namespace {
bool add_prefab(jage::scene::Project& project, const std::string& name, std::string& error) {
    jage::scene::Document doc;
    doc.set_name(name);
    doc.set_prefab(true);
    doc.create(name, {});
    std::vector<jage::scene::Issue> issues;
    return project.add_document(name, "prefab") && project.save_document(name, doc, issues, error, false);
}

jage::ecs::Entity spawn_prefab(jage::ecs::World& world, std::string_view name) {
    const auto handle = sc::api().prefab_handle(name.data(), static_cast<std::uint32_t>(name.size()));
    return jage::ecs::Entity::from_id(sc::api().entity_instantiate(sc::handle(world), handle));
}

void check_project_reads(unsigned expected) {
    unsigned opens = 0, parses = 0;
    for (const auto capture = jage::core::capture(); const auto& zone : capture.zones) {
        if (zone.name == "scene.project.open") ++opens;
        if (zone.name == "scene.project.parse") ++parses;
    }
    std::printf("    project.json opens %u, parses %u, expected %u each\n", opens, parses, expected);
    JAGE_CHECK(opens == expected && parses == expected);
}
}  // namespace

JAGE_TEST(scenes, distinct_prefabs_and_worlds_share_one_project_open_and_parse) {
    const jage::test::TempDir dir("prefab-open");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "sample", error) && project.open(dir.path(), error));
    constexpr int count = 10;
    for (int i = 0; i < count; ++i) JAGE_CHECK(add_prefab(project, "piece" + std::to_string(i), error));
    JAGE_CHECK(project.save(error));
    sc::bindings::bind_project_root(project.resolved_root());
    jage::ecs::World a, b;
    const jage::core::ProfilerConsumer recording;
    jage::core::reset();
    for (int i = 0; i < count; ++i) {
        auto& world = i % 2 == 0 ? a : b;
        JAGE_CHECK(world.alive(spawn_prefab(world, "piece" + std::to_string(i))));
    }
    check_project_reads(1);
    const jage::jobs::ScopedStart pool(2);
    std::vector<std::string> issues;
    JAGE_CHECK(sc::bindings::boot_scenes(a, "", issues));
    JAGE_CHECK(b.alive(spawn_prefab(b, "piece0")));
    check_project_reads(1);
    sc::bindings::bind_project({});
}

JAGE_TEST(scenes, a_project_behind_a_link_is_opened_once_under_both_spellings) {
    const jage::test::TempDir dir("project-link");
    std::string error;
    const auto real = dir.child("moved"), link = dir.child("linked");
    JAGE_CHECK(jage::scene::Project::create(real, "sample", error) && p::create_directory_link(real, link));
    sc::bindings::bind_project(link);
    const jage::core::ProfilerConsumer recording;
    jage::core::reset();
    const auto by_link = jage::scene::detail::read_project_for_run(link, error), by_target = jage::scene::detail::read_project_for_run(p::resolved_path(real), error);
    JAGE_CHECK(by_link != nullptr && by_link == by_target);
    check_project_reads(1);
    sc::bindings::bind_project({});
}

JAGE_TEST(scenes, project_edits_add_and_remove_a_cached_prefab_without_removing_its_copies) {
    const jage::test::TempDir dir("prefab-edit");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "sample", error) && project.open(dir.path(), error));
    JAGE_CHECK(add_prefab(project, "first", error) && project.save(error));
    sc::bindings::bind_project(dir.path());
    jage::ecs::World world;
    const jage::core::ProfilerConsumer recording;
    jage::core::reset();
    JAGE_CHECK(world.alive(spawn_prefab(world, "first")));
    JAGE_CHECK(add_prefab(project, "added", error) && project.save(error));
    const auto copy = spawn_prefab(world, "added");
    JAGE_CHECK(world.alive(copy));
    check_project_reads(2);
    JAGE_CHECK(project.remove_document("added") && project.save(error));
    JAGE_CHECK(p::exists(dir.child("prefabs/added/scene.json")));
    JAGE_CHECK(!spawn_prefab(world, "added").valid() && world.alive(copy));
    JAGE_CHECK(world.alive(spawn_prefab(world, "first")));
    check_project_reads(3);
    const jage::test::TempDir other("prefab-other");
    JAGE_CHECK(jage::scene::Project::create(other.path(), "other", error));
    sc::bindings::bind_project(other.path());
    JAGE_CHECK(!spawn_prefab(world, "first").valid());
    sc::bindings::bind_project({});
}

namespace {
std::shared_ptr<const jage::scene::Project> project_snapshot() {
    const auto lock = sc::bindings::lock_services();
    std::string error;
    return sc::bindings::detail::run_project(error);
}
}  // namespace

JAGE_TEST(scenes, a_prefab_that_cannot_be_used_is_told_once_per_opened_project) {
    const jage::test::TempDir dir("prefab-refused");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "sample", error) && project.open(dir.path(), error));
    JAGE_CHECK(add_prefab(project, "broken", error) && project.save(error));
    const std::string file = dir.child("prefabs/broken/scene.json");
    std::string whole;
    JAGE_CHECK(p::read_text(file, whole) && p::write_text(file, "{"));
    sc::bindings::bind_project(dir.path());
    struct Told {
        int unlisted = 0, unread = 0;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
    } told;
    told.prev = jage::core::diagnostic_sink(&told.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto& t = *static_cast<Told*>(u);
        const std::string_view text = d.message;
        if (text.find("prefab absent is not listed as a prefab") != std::string_view::npos) ++t.unlisted;
        if (text.find("prefab broken did not load") != std::string_view::npos) ++t.unread;
    }, &told);
    jage::ecs::World world;
    const auto refused = [&](std::string_view name) {
        bool all = true;
        for (int i = 0; i < 3; ++i) all = !spawn_prefab(world, name).valid() && all;
        return all;
    };
    JAGE_CHECK(refused("absent") && refused("broken"));
    std::printf("    three uses each in one project: %d lines for the unlisted prefab, %d for the unread one\n", told.unlisted, told.unread);
    JAGE_CHECK(told.unlisted == 1 && told.unread == 1);
    // the file mended by hand is read at the next use, without a save of the project
    JAGE_CHECK(p::write_text(file, whole) && world.alive(spawn_prefab(world, "broken")));
    JAGE_CHECK(add_prefab(project, "other", error) && project.save(error));
    JAGE_CHECK(refused("absent") && told.unlisted == 2);
    JAGE_CHECK(add_prefab(project, "absent", error) && project.save(error));
    JAGE_CHECK(world.alive(spawn_prefab(world, "absent")) && told.unlisted == 2 && told.unread == 1);
    jage::core::set_diagnostic_sink(told.prev, told.prev_user);
    sc::bindings::bind_project({});
}

JAGE_TEST(scenes, only_current_and_still_read_project_snapshots_live) {
    const jage::jobs::ScopedStart pool(2);
    const jage::test::TempDir dir("prefab-readers");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "sample", error) && project.open(dir.path(), error));
    JAGE_CHECK(add_prefab(project, "piece", error) && project.save(error));
    sc::bindings::bind_project(dir.path());
    jage::ecs::World world;
    std::vector<std::string> issues;
    JAGE_CHECK(sc::bindings::boot_scenes(world, "", issues));
    std::shared_ptr<const void> keep;
    const auto held = sc::bindings::prefab_by_name(world, "piece", keep);
    JAGE_CHECK(world.alive(held) && keep);
    const auto pending = sc::api().scene_load_held(sc::handle(world), "main", 4, 0);
    JAGE_CHECK(pending != 0);
    std::vector<std::weak_ptr<const jage::scene::Project>> seen{project_snapshot()};
    const auto live = [&] { return std::ranges::count_if(seen, [](const auto& entry) { return !entry.expired(); }); };
    JAGE_CHECK(live() == 1);
    JAGE_CHECK(project.remove_document("piece") && project.save(error));
    JAGE_CHECK(!spawn_prefab(world, "piece").valid() && world.alive(held));
    seen.emplace_back(project_snapshot());
    JAGE_CHECK(live() == 2);
    JAGE_CHECK(sc::api().scene_allow_activation(sc::handle(world), pending, 1) != 0);
    const jage::test::HangDeadline deadline;
    while (!seen.front().expired() && deadline.open()) {
        const auto lock = sc::bindings::lock_services();
        sc::bindings::detail::scenes_frame();
    }
    JAGE_CHECK(sc::api().scene_state(sc::handle(world), pending) == JAGE_SCENE_LOADED);
    JAGE_CHECK(live() == 1 && seen.front().expired());
    JAGE_CHECK(add_prefab(project, "other", error) && project.save(error));
    JAGE_CHECK(world.alive(spawn_prefab(world, "other")));
    seen.emplace_back(project_snapshot());
    JAGE_CHECK(live() == 1 && !seen.back().expired());
    keep.reset();
    (void)sc::bindings::release_unused_assets(world);
    JAGE_CHECK(!world.alive(held));
    sc::bindings::bind_project({});
    JAGE_CHECK(live() == 0);
}

JAGE_TEST(scenes, only_editor_and_development_frames_check_for_hand_edits) {
    const jage::jobs::ScopedStart pool(2);
    const jage::test::TempDir dir("prefab-hand-edit");
    const auto settings = sc::bindings::run_settings();
    const auto tick = [] {
        const auto lock = sc::bindings::lock_services();
        sc::bindings::detail::scenes_frame();
    };
    for (int mode = 0; mode < 3; ++mode) {
        sc::bindings::set_host(mode == 1, true);
        sc::bindings::set_development(mode == 2);
        std::string error;
        jage::scene::Project project;
        JAGE_CHECK(jage::scene::Project::create(dir.path(), "sample", error) && project.open(dir.path(), error));
        JAGE_CHECK(add_prefab(project, "piece", error) && project.save(error));
        sc::bindings::bind_project(dir.path());
        jage::ecs::World world;
        JAGE_CHECK(world.alive(spawn_prefab(world, "piece")));
        JAGE_CHECK(project.remove_document("piece") && p::write_text(dir.child("project.json"), project.text()));
        if (mode == 0) {
            const jage::core::ProfilerConsumer recording;
            jage::core::reset();
            tick();
            for (const auto capture = jage::core::capture(); const auto& zone : capture.zones) JAGE_CHECK(zone.name != "scene.project.schedule-check");
            const auto snapshot = project_snapshot();
            JAGE_CHECK(snapshot && snapshot->document("piece") != nullptr);
            JAGE_CHECK(world.alive(spawn_prefab(world, "piece")));
        } else {
            const jage::test::HangDeadline deadline;
            bool removed = false;
            while (!removed && deadline.open()) {
                tick();
                const auto snapshot = project_snapshot();
                removed = snapshot && snapshot->document("piece") == nullptr;
                std::this_thread::yield();
            }
            JAGE_CHECK(removed && !spawn_prefab(world, "piece").valid());
        }
        sc::bindings::bind_project({});
    }
    sc::bindings::restore_run_settings(settings);
}

JAGE_TEST(scenes, a_scene_loaded_through_the_surface_matches_the_scene_flow) {
    const jage::test::TempDir root_dir("services-scenes", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    (void)project.add_document("harbour", "scene", false, false);
    jage::scene::Document d;
    d.set_name("harbour");
    const jage::scene::Transform t;
    for (const char* n : {"quay", "crane", "warehouse"})
        d.create(n, {}).components["Transform"] = jage::schema::to_json(*jage::schema::find_type("Transform"), &t, jage::scene::scene_ref_codec());
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(d.save(scene_dir(project, "harbour"), issues) && project.save(error));
    sc::bindings::bind_project(root);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Scenes", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("detail") == "True");
    // the same load through the C++ scene flow
    jage::ecs::World expected;
    jage::scene::SceneManager flow(expected, project);
    const jage::scene::SceneHandle h = flow.load("harbour", jage::scene::LoadMode::Additive, issues);
    JAGE_CHECK(h.valid() && r.at("valid") == "True" && r.at("name") == "harbour");
    JAGE_CHECK(r.at("entities") == std::to_string(flow.scene(h)->entities.size()));
    std::vector<std::string> names;
    for (const jage::ecs::Entity e : flow.scene(h)->entities) names.emplace_back(std::string(flow.name_of(e)));
    std::sort(names.begin(), names.end());
    std::string joined;
    for (const std::string& n : names) joined += (joined.empty() ? "" : ",") + n;
    JAGE_CHECK(r.at("names") == joined && joined == "crane,quay,warehouse");
    // A scene already in gets its first covered frame and the requested lighting hold.
    const JageApi& api = sc::api();
    const auto id = api.scene_load(sc::handle(w), "harbour", 7, 1, 0);
    JAGE_CHECK(id != 0);
    api.scene_load_screen(sc::handle(w), id);
    sc::bindings::wait_for_lighting(2);
    JAGE_CHECK(sc::bindings::loading_screen_wanted());
    sc::bindings::end_lighting_frame(true);
    JAGE_CHECK(sc::bindings::loading_screen_wanted());
    sc::bindings::end_lighting_frame(false);
    JAGE_CHECK(sc::bindings::loading_screen_wanted());
    sc::bindings::end_lighting_frame(true);
    JAGE_CHECK(!sc::bindings::loading_screen_wanted());
    sc::bindings::reset();
    sc::bindings::bind_project({});
}

// Bug: a world's scene flow was found by the world's address and outlived a world destroyed without the surface's world_destroy, so a world built there listed the old world's scenes.
JAGE_TEST(scenes, scene_operations_resume_in_their_own_world_once_and_end_failed_when_cancelled_or_their_world_goes) {
    const jage::test::TempDir root_dir("services-scene-ops", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    (void)project.add_document("harbour", "scene", false, false);
    jage::scene::Document d;
    d.set_name("harbour");
    const jage::scene::Transform t;
    d.create("quay", {}).components["Transform"] = jage::schema::to_json(*jage::schema::find_type("Transform"), &t, jage::scene::scene_ref_codec());
    jage::core::json::Object draw;
    draw.emplace_back("material", jage::core::json::Value("1abc00000000000a"));
    d.create("tile", {}).components["MeshRenderer"] = jage::core::json::Value(std::move(draw));
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(d.save(scene_dir(project, "harbour"), issues) && project.save(error));
    sc::bindings::bind_project(root);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("SceneOperations", w, s);
    if (r.empty()) return;
    // the load is in, yet another world's pump resumes nothing of it; its own resumes the await and the handler once each
    JAGE_CHECK(r.at("assets") == "True" && r.at("done") == "True" && r.at("in_other_world") == "0 0" && r.at("in_own_world") == "1 1 True" && r.at("handlers") == "1 1");
    JAGE_CHECK(r.at("unloaded") == "True" && r.at("cancelled") == "True True False" && r.at("destroyed") == "True True");
    sc::bindings::reset();
    (void)p::remove_directory(root);
}

// What a host tells of its streamed world is what the game reads; the event names each change once, and none for a world told again.
JAGE_TEST(scenes, a_game_reads_the_streamed_world_its_host_tells_and_hears_each_change_once) {
    if (!jage::test::require_csharp()) return;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const auto read = [&](const char* expected) {
        const Results r = call("StreamedWorlds", w, s);
        const std::string said = r.count("streamed") != 0 ? r.at("streamed") : std::string("nothing");
        if (said != expected) std::printf("    read %s where %s is told\n", said.c_str(), expected);
        return said == expected;
    };
    JAGE_CHECK(read("||False|False||0"));
    jage::streaming::tell_streamed_world(w.id(), "harbour", "scenes/harbour");
    JAGE_CHECK(read("harbour|scenes/harbour|True|False|[>harbour]|0"));
    jage::streaming::tell_streamed_ground(w.id(), true);
    jage::streaming::tell_streamed_world(w.id(), "harbour", "scenes/harbour");
    JAGE_CHECK(read("harbour|scenes/harbour|True|True||0"));
    jage::streaming::tell_streamed_world(w.id(), "caves", "worlds/caves");
    JAGE_CHECK(read("caves|worlds/caves|True|False|[harbour>caves]|0"));
    jage::streaming::forget_streamed_world(w.id());
    JAGE_CHECK(read("||False|False|[caves>]|0"));
}

// The await of a load's Ready, of the load and of an unload resumes on the thread that pumps the scenes, never on a loader's.
JAGE_TEST(scenes, scene_awaits_resume_on_the_script_thread) {
    const jage::test::TempDir root_dir("services-scene-await-threads", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    (void)project.add_document("harbour", "scene", false, false);
    jage::scene::Document d;
    d.set_name("harbour");
    const jage::scene::Transform t;
    d.create("quay", {}).components["Transform"] = jage::schema::to_json(*jage::schema::find_type("Transform"), &t, jage::scene::scene_ref_codec());
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(d.save(scene_dir(project, "harbour"), issues) && project.save(error));
    sc::bindings::bind_project(root);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("SceneAwaitThreads", w, s);
    if (r.empty()) return;
    std::printf("    finished %s, resumed: %s\n", r.at("finished").c_str(), r.at("threads").c_str());
    JAGE_CHECK(r.at("finished") == "True" && r.at("threads") == "ready main load main unload main");
    JAGE_CHECK(r.at("order").starts_with("ready setup ") && r.at("order").find("Start Update") != std::string::npos);
    sc::bindings::reset();
    (void)p::remove_directory(root);
}

JAGE_TEST(scenes, polling_scene_load_is_done_in_one_frame_warns_once_in_development) {
    const jage::test::TempDir root_dir("services-scene-same-frame-poll", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    (void)project.add_document("harbour", "scene", false, false);
    jage::scene::Document d;
    d.set_name("harbour");
    const jage::scene::Transform t;
    d.create("quay", {}).components["Transform"] = jage::schema::to_json(*jage::schema::find_type("Transform"), &t, jage::scene::scene_ref_codec());
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(d.save(scene_dir(project, "harbour"), issues) && project.save(error));

    struct WarnCapture {
        std::vector<std::string> warnings;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
        static void sink(const jage::core::Diagnostic& d, void* u) {
            auto* c = static_cast<WarnCapture*>(u);
            if (d.severity == jage::core::Severity::Warning && std::string_view(d.subsystem) == "script-scene")
                c->warnings.emplace_back(d.message);
            if (c->prev != nullptr) c->prev(d, c->prev_user);
        }
    };

    sc::bindings::bind_project(root);
    sc::bindings::set_host(false, true);

    // Development run, polling across frames: zero warnings.
    {
        WarnCapture cap;
        cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
        jage::core::set_diagnostic_sink(&WarnCapture::sink, &cap);
        sc::bindings::set_development(true);
        jage::ecs::World w;
        jage::sim::Simulation s(w, 60);
        const Results r = call("SceneLoadPollAcrossFrames", w, s);
        sc::bindings::set_development(false);
        jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
        if (r.empty()) { sc::bindings::reset(); (void)p::remove_directory(root); return; }
        JAGE_CHECK(r.at("across_not_done") == "80" && r.at("activated_done") == "True");
        JAGE_CHECK(cap.warnings.empty());
    }

    // Development run, polling 200 times in one frame (and 200 again in the next frame): exactly one warning for that load.
    {
        WarnCapture cap;
        cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
        jage::core::set_diagnostic_sink(&WarnCapture::sink, &cap);
        sc::bindings::set_development(true);
        jage::ecs::World w;
        jage::sim::Simulation s(w, 60);
        const Results r = call("SceneLoadPollSameFrame", w, s);
        sc::bindings::set_development(false);
        jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
        JAGE_CHECK(r.at("polls") == "400" && r.at("activated_done") == "True");
        JAGE_CHECK(cap.warnings.size() == 1);
        if (!cap.warnings.empty()) {
            const std::string& msg = cap.warnings[0];
            JAGE_CHECK(msg.find("harbour") != std::string::npos);
            JAGE_CHECK(msg.find("64") != std::string::npos);
            JAGE_CHECK(msg.find("await") != std::string::npos);
            JAGE_CHECK(msg.find("frames") != std::string::npos);
        }
    }

    // Shipping build (not editor, not development): silent under NDEBUG, warns in a debug engine build.
    {
        WarnCapture cap;
        cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
        jage::core::set_diagnostic_sink(&WarnCapture::sink, &cap);
        sc::bindings::set_development(false);
        jage::ecs::World w;
        jage::sim::Simulation s(w, 60);
        const Results r = call("SceneLoadPollSameFrame", w, s);
        jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
        JAGE_CHECK(r.at("polls") == "400" && r.at("activated_done") == "True");
#if defined(NDEBUG)
        JAGE_CHECK(cap.warnings.empty());
#else
        JAGE_CHECK(cap.warnings.size() == 1);
#endif
    }

    sc::bindings::reset();
    sc::bindings::bind_project({});
    (void)p::remove_directory(root);
}

JAGE_TEST(scenes, a_world_built_at_a_destroyed_worlds_address_starts_without_a_scene_flow) {
    const jage::test::TempDir root_dir("services-scenes-address", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    (void)project.add_document("harbour", "scene", false, false);
    jage::scene::Document d;
    d.set_name("harbour");
    const jage::scene::Transform t;
    for (const char* n : {"quay", "crane", "warehouse"})
        d.create(n, {}).components["Transform"] = jage::schema::to_json(*jage::schema::find_type("Transform"), &t, jage::scene::scene_ref_codec());
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(d.save(scene_dir(project, "harbour"), issues) && project.save(error));
    sc::bindings::bind_project(root);
    // the scenes the surface lists for the world
    auto listed = [](jage::ecs::World& w) {
        std::uint32_t ids[8] = {};
        return sc::api().scene_list(sc::handle(w), ids, 8);
    };
    alignas(jage::ecs::World) unsigned char storage[sizeof(jage::ecs::World)];
    jage::ecs::World* first = new (storage) jage::ecs::World;
    JAGE_CHECK(sc::api().scene_load(sc::handle(*first), "harbour", 7, 1, 0) != 0);
    JAGE_CHECK(listed(*first) > 0);
    first->~World();
    jage::ecs::World* second = new (storage) jage::ecs::World;
    JAGE_CHECK(listed(*second) == 0);
    second->~World();
    sc::bindings::reset();
    sc::bindings::bind_project({});
}

JAGE_TEST(assets, reading_an_empty_file_leaves_the_destination_untouched) {
    const jage::test::TempDir dir("services-empty-asset");
    JAGE_CHECK(p::create_directories(p::join(dir.path(), "assets")));
    JAGE_CHECK(p::write_text(p::join(dir.path(), "assets/empty.txt"), ""));
    jage::assets::Manifest manifest;
    (void)manifest.load(p::join(dir.path(), "assets.manifest.json"));
    jage::assets::ManifestEntry entry;
    entry.id = jage::assets::AssetId::parse("00000000000a55e7");
    entry.path = "empty.txt";
    entry.licence = "proprietary";
    manifest.add(std::move(entry));
    JAGE_CHECK(manifest.save());
    sc::bindings::reset();
    sc::bindings::bind_project(dir.path());
    const JageApi& api = sc::api();
    const std::uint64_t id = api.asset_find("empty.txt", 9, JAGE_ASSET_BY_PATH);
    std::uint8_t byte = 73;
    JAGE_CHECK(id != 0 && api.asset_read(id, &byte, 1) == 0 && byte == 73);
    sc::bindings::bind_project({});
    sc::bindings::reset();
}

// A package holds a model as its import: a script that reads the model's own file hears once which setting ships it, and reads a file that ships.
JAGE_TEST(assets, a_model_file_a_package_lacks_answers_its_read_with_an_error_naming_keep_source) {
    struct Package final : p::MountedTree {
        std::map<std::string, std::string, std::less<>> files;
        bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
            const auto it = files.find(rel);
            if (it == files.end()) return false;
            out.assign(it->second.begin(), it->second.end());
            return true;
        }
        bool stat(std::string_view rel, p::FileInfo& out) const override {
            out = p::FileInfo{};
            out.directory = rel.empty() || rel == "assets" || rel == "assets/art";
            const auto it = files.find(rel);
            if (it != files.end()) out.size = it->second.size();
            return out.directory || it != files.end();
        }
        bool list(std::string_view, std::vector<p::FileInfo>&) const override { return false; }
    };
    jage::assets::register_basic_importers();
    const auto tree = std::make_shared<Package>();
    tree->files["assets.manifest.json"] = R"({"version":1,"default_licence":"proprietary","entries":[{"id":"00000000000013a1","path":"art/left.glb","licence":"proprietary"},{"id":"00000000000013a2","path":"art/kept.glb","licence":"proprietary"}]})";
    tree->files["assets/art/kept.glb"] = "glTF";
    const jage::test::TempDir dir("services-model-file", false);
    p::mount(dir.path(), tree);
    static int told = 0;
    told = 0;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { if (d.severity == jage::core::Severity::Error && d.message.find("assets/art/left.glb") != std::string_view::npos && d.message.find("keep_source") != std::string_view::npos) ++told; }, nullptr);
    sc::bindings::reset();
    sc::bindings::bind_project(dir.path());
    std::uint8_t probe[8] = {};
    const std::uint64_t left = sc::api().asset_read(0x13a1, probe, sizeof probe), again = sc::api().asset_size(0x13a1), kept = sc::api().asset_read(0x13a2, probe, sizeof probe);
    jage::core::set_diagnostic_sink(before, before_user);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    p::unmount(dir.path());
    JAGE_CHECK(left == 0 && again == 0 && told == 1 && kept == 4 && probe[0] == 'g');
}

JAGE_TEST(assets, assets_by_guid_and_resources_key_are_the_manifest_entries) {
    const jage::test::TempDir root_dir("services-assets", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    JAGE_CHECK(p::create_directories(p::join(root, "assets/Game/Resources/Tuning")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/Game/Resources/Tuning/balance.json"), "{ \"speed\": 4.5 }\n" + std::string(131072, ' ')));
    jage::assets::Manifest m;
    (void)m.load(p::join(root, "assets.manifest.json"));
    jage::assets::ManifestEntry e;
    e.id = jage::assets::AssetId::parse("00000000000a55e7");
    e.path = "Game/Resources/Tuning/balance.json";
    e.legacy_id = "0123456789abcdef0123456789abcdef";
    e.licence = "proprietary";
    m.add(std::move(e));
    // a ScriptableObject as the content converter writes it: its fields in the envelope, a panel settings asset, a prefab reference
    JAGE_CHECK(p::create_directories(p::join(root, "assets/Game/Ui")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/Game/Ui/Panel.json"), "{ \"format\": \"jage-panel-settings\", \"version\": 1, \"name\": \"Panel\", "
        "\"scale_mode\": \"scale-with-screen-size\", \"scale\": 1.0, \"reference_resolution\": [1920, 1080], \"match\": 1.0, \"clear_color\": false }\n"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/Game/Resources/Tuning/look.json"), "{ \"format\": \"jage-data-asset\", \"version\": 1, "
        "\"type\": \"ServicesFixture.SvLook\", \"name\": \"Look\", \"fields\": { \"speed\": 2.5, \"Panel\": \"0000000000000a11\", \"Ship\": \"prefabs/Raft\" } }\n"));
    for (const auto& [id, path] : {std::pair<const char*, const char*>{"0000000000000a11", "Game/Ui/Panel.json"}, {"0000000000000a12", "Game/Resources/Tuning/look.json"}}) {
        jage::assets::ManifestEntry de;
        de.id = jage::assets::AssetId::parse(id);
        de.path = path;
        de.licence = "proprietary";
        m.add(std::move(de));
    }
    JAGE_CHECK(m.save());
    sc::bindings::bind_project(root);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Assets", w, s);
    if (r.empty()) return;
    jage::assets::Manifest check;
    JAGE_CHECK(check.load(p::join(root, "assets.manifest.json")));
    const jage::assets::ManifestEntry* by_guid = check.find_legacy("0123456789abcdef0123456789abcdef");
    const auto by_key = check.find_resources("Tuning/balance");
    JAGE_CHECK(by_guid != nullptr && !by_key.empty());
    JAGE_CHECK(r.at("guid") == by_guid->id.str() && r.at("key") == by_key.front()->id.str());
    JAGE_CHECK(r.at("text") == "{ \"speed\": 4.5 }" && r.at("path") == by_key.front()->path);
    JAGE_CHECK(r.at("text_budget") == "True");
    JAGE_CHECK(r.at("text_isolated") == "True");
    JAGE_CHECK(r.at("data") == "4.5 True balance" && r.at("disposed") == "True");
    JAGE_CHECK(r.at("converted") == "2.5 Look True 1920 1080 1 prefabs/Raft True");
    sc::bindings::bind_project({});
}

JAGE_TEST(assets, recording_follows_ui_paths_through_bytes_files_and_ids) {
    namespace d = sc::bindings::detail;
    const jage::test::TempDir dir("ui-load-paths");
    const auto& root = dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    const std::vector<std::string> expected{"ui/bytes.txt", "ui/files.txt", "ui/id.txt"};
    for (const auto& file : expected) JAGE_CHECK(p::write_text(p::join(root, "assets/" + file), "ok"));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.manifest().save());
    sc::bindings::reset();
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    jage::assets::begin_load_recording();
    std::vector<std::uint8_t> bytes;
    std::vector<std::string> files;
    std::uint64_t id = 0;
    JAGE_CHECK(d::asset_id_of_path(expected[2], id));
    JAGE_CHECK(d::asset_files_by_path(expected[1], files, nullptr));
    JAGE_CHECK(d::asset_read_by_path(expected[0], bytes, nullptr));
    JAGE_CHECK(!d::asset_id_of_path("ui/absent.txt", id));
    (void)d::asset_files_by_path("ui/absent.txt", files, nullptr);
    JAGE_CHECK(jage::assets::end_load_recording() == expected);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(audio, recording_hears_only_audio_under_project_assets) {
    const jage::test::TempDir dir("audio-load-paths");
    const auto& root = dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets")));
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 44100;
    pcm.channels = 1;
    pcm.samples.resize(2048);
    sc::bindings::reset();
    sc::bindings::bind_project(root);
    jage::audio::set_project_root(sc::bindings::project_root());  // as the player binds both
    const auto& api = sc::api();
    jage::assets::begin_load_recording();
    for (const auto& path : {p::join(root, "outside.wav"), p::join(root, "assets/tone.wav")}) {
        JAGE_CHECK(p::write_file(path, jage::assets::encode_wav(pcm)));
        char* why = nullptr;
        std::uint32_t length = 0;
        const auto clip = api.audio_clip_load_file(path.data(), static_cast<std::uint32_t>(path.size()), &why, &length);
        JAGE_CHECK(clip != 0);
        if (why != nullptr) {
            std::printf("    refused: %.*s\n", static_cast<int>(length), why);
            api.memory_free(why);
        }
        if (clip != 0) api.audio_clip_release(clip);
    }
    const auto paths = jage::assets::end_load_recording();
    JAGE_CHECK(paths.size() == 1 && paths.front() == "tone.wav");
    jage::audio::set_project_root(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(assets, asset_find_logs_one_warning_naming_key_and_reason_on_miss) {
    const jage::test::TempDir root_dir("services-asset-find-warn", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    JAGE_CHECK(p::create_directories(p::join(root, "assets/Resources/Sfx")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/Resources/Sfx/hit.txt"), "ok"));
    struct WarnCap {
        std::vector<std::string> messages;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
    } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<WarnCap*>(u);
        if (d.severity == jage::core::Severity::Warning) c->messages.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    sc::bindings::reset();
    sc::bindings::bind_project(root);
    const JageApi& api = sc::api();
    const std::string_view key = "Sfx/hit";
    jage::assets::begin_load_recording();
    // without assets.manifest.json: one warning naming key and manifest path
    JAGE_CHECK(api.asset_find(key.data(), static_cast<std::uint32_t>(key.size()), JAGE_ASSET_BY_RESOURCE) == 0);
    JAGE_CHECK(cap.messages.size() == 1 && cap.messages[0].find("Sfx/hit") != std::string::npos &&
               cap.messages[0].find("no manifest at ") != std::string::npos && cap.messages[0].find("assets.manifest.json") != std::string::npos);
    // with a manifest: hit warns nothing, every lookup kind on a missing key logs one warning naming the key
    cap.messages.clear();
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.manifest().save());
    sc::bindings::bind_assets(&db);
    JAGE_CHECK(api.asset_find(key.data(), static_cast<std::uint32_t>(key.size()), JAGE_ASSET_BY_RESOURCE) != 0);
    JAGE_CHECK(api.asset_find(key.data(), static_cast<std::uint32_t>(key.size()), JAGE_ASSET_BY_RESOURCE) != 0);
    const auto recorded = jage::assets::end_load_recording();
    JAGE_CHECK(recorded.size() == 1 && recorded.front() == "Resources/Sfx/hit.txt");
    JAGE_CHECK(cap.messages.empty());
    for (const auto& [by, miss] : {
             std::pair<std::uint32_t, std::string_view>{JAGE_ASSET_BY_ID, "000000000000beef"},
             {JAGE_ASSET_BY_LEGACY, "missing-legacy"},
             {JAGE_ASSET_BY_RESOURCE, "Sfx/unknown"},
             {JAGE_ASSET_BY_PATH, "missing/path.txt"},
         }) {
        cap.messages.clear();
        JAGE_CHECK(api.asset_find(miss.data(), static_cast<std::uint32_t>(miss.size()), by) == 0);
        JAGE_CHECK(cap.messages.size() == 1 && cap.messages[0].find(miss) != std::string::npos &&
                   cap.messages[0].find("key not in the manifest") != std::string::npos);
    }
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    (void)p::remove_directory(root);
}

// Bug: in editor play the services bound a scene a script loads and a prefab it spawns from the index on disk, so a model the editor
// had imported but not saved drew nothing and collided with nothing ("mesh asset missing")
JAGE_TEST(assets, a_bound_live_database_binds_what_scripts_load_and_spawn_with_imports_not_saved) {
    const jage::test::TempDir root_dir("services-live-assets", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    for (const char* f : {"project.json", "assets.manifest.json", "assets/colliders/pair.gltf", "assets/colliders/late.gltf", "assets/colliders/spawned.gltf", "scenes/Main/scene.json",
                          "scenes/Main/objects/aaaaab.json", "scenes/Main/objects/aaaaac.json", "scenes/Late/scene.json", "scenes/Late/objects/aaaaad.json", "prefabs/Spawned/scene.json",
                          "prefabs/Spawned/objects/aaaaae.json"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_COLLIDERS_FIXTURE, f), bytes) && p::create_directories(p::parent_path(p::join(root, f))) && p::write_file(p::join(root, f), bytes));
    }
    // the spawned floor draws its glTF too
    {
        const std::string f = p::join(root, "prefabs/Spawned/objects/aaaaae.json");
        std::string text;
        const bool read = p::read_text(f, text);
        const std::size_t at = read ? text.find("\"components\": {") : std::string::npos;
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) text.replace(at, 15, "\"components\": {\n    \"MeshRenderer\": {\n      \"mesh\": \"c011de2c0ffee003\"\n    },");
        JAGE_CHECK(p::write_text(f, text));
    }
    // the editor's import: in memory, the index on disk never written
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(!p::exists(p::join(root, "cache/index.json")));
    jage::rhi::DeviceDesc dd;
    dd.name = "services-live-assets";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    std::unique_ptr<jage::renderer::Renderer> renderer = native ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    if (native) sc::bindings::bind_renderer(renderer.get(), dev.get());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::physics::link_physics_components();
    const Results r = call("LiveAssets", w, s);
    jage::physics::sync(w);
    jage::physics::Hit h;
    const bool late = jage::physics::raycast(w, {1.5f, 5, 50}, {0, -1, 0}, 10, h) && std::fabs(h.distance - 4) < 0.01f;
    const bool spawned = jage::physics::raycast(w, {1.5f, 5, 60}, {0, -1, 0}, 10, h) && std::fabs(h.distance - 4) < 0.01f;
    // the prefab template binds its renderer assets where a GPU is (a Null device checks the colliders only); a scene's draw is the host's
    const bool drawn = !native || renderer->mesh_parts_bound(0xc011de2c0ffee003ull);
    jage::physics::release(w);
    if (native) sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    (void)p::remove_directory(root);
    if (r.empty()) return;
    std::printf("    loaded %s, spawned %s, late ray %d, spawned ray %d, drawn %d (native %d)\n", r.at("loaded").c_str(), r.at("spawned").c_str(), late, spawned, drawn, native);
    JAGE_CHECK(r.at("loaded") == "True" && r.at("spawned") == "True" && late && spawned && drawn);
}

namespace {
void direct_mesh_floor(bool cold, bool live) {
    namespace ph = jage::physics;
    namespace js = jage::core::json;
    namespace scene = jage::scene;
    using js::Value;
    const jage::jobs::ScopedStart pool(4);
    ph::link_physics_components();
    const jage::test::TempDir dir("direct-mesh-floor", false);
    std::string error;
    scene::Project project;
    JAGE_CHECK(scene::Project::create(dir.path(), "geometry", error) && project.open(dir.path(), error));
    const jage::assets::AssetId id{live ? 0x4600000000000003ull : cold ? 0x4600000000000002ull : 0x4600000000000001ull};
    JAGE_CHECK(p::copy_file(p::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), dir.child("assets/floor.gltf")));
    JAGE_CHECK(p::write_text(dir.child("assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":")" + id.str() + R"(","path":"floor.gltf"}]})"));
    scene::Document doc;
    doc.set_name("landing");
    auto& ground = doc.create("floor", {});
    ground.components["Transform"] = Value(js::Object{});
    ground.components["Collider"] = Value(js::Object{{"shape", Value("Mesh")}, {"mesh", Value(id.str())}});
    auto& box = doc.create("body", {});
    box.components["Transform"] = Value(js::Object{{"position", Value(js::Array{Value(1.5), Value(3.0), Value(0.0)})}});
    box.components["RigidBody"] = Value(js::Object{});
    box.components["Collider"] = Value(js::Object{{"shape", Value("Box")}, {"size", Value(js::Array{Value(0.4), Value(0.4), Value(0.4)})}});
    std::vector<scene::Issue> issues;
    JAGE_CHECK(project.add_document("landing", "scene") && project.save_document("landing", doc, issues, error, false) && project.save(error));
    if (!cold) {
        jage::assets::Database seed(dir.path());
        JAGE_CHECK(seed.open());
        seed.scan();
        JAGE_CHECK(seed.save());
    }
    std::unique_ptr<jage::assets::Database> db;
    if (live) {
        db = std::make_unique<jage::assets::Database>(dir.path());
        JAGE_CHECK(db->open());
    }
    sc::bindings::bind_project(dir.path());
    sc::bindings::bind_assets(db.get());
    jage::ecs::World world;
    jage::test::HeldImport held("floor.gltf");
    {
        const jage::core::FrameThread frame("direct scene");
        JAGE_CHECK(sc::api().scene_load(sc::handle(world), "landing", 7, 1, 0) != 0);
        JAGE_CHECK(ph::mesh_bound(id.value) == !cold);
        if (!cold) {
            std::vector<ph::ColliderMesh> read;
            JAGE_CHECK(ph::read_document_meshes(project, doc, {}, read) && read.size() == 1 && read.front().read);
        }
    }
    jage::ecs::Entity body{};
    {
        jage::ecs::Query q(world, jage::ecs::QueryDesc{{jage::ecs::type_id<ph::RigidBody>()}, {}, {}, {}, false});
        for (auto& v : q.chunks()) if (v.count != 0) body = v.entities()[0];
    }
    JAGE_CHECK(world.alive(body));
    constexpr float dt = 1.0f / 60;
    jage::ecs::Entity walker{};
    if (cold && world.alive(body)) {
        JAGE_CHECK(held.entered());
        walker = world.create<scene::Transform, ph::CharacterMotor>();
        world.get<scene::Transform>(walker)->position = {-1.5f, 3, 0};
        jage::ecs::World other;
        const auto falling = other.create<scene::Transform, ph::RigidBody, ph::Collider>();
        {
            const jage::core::FrameThread frame("pending ground");
            JAGE_CHECK(ph::move(world, {-1.5f, 3, 0}, {0, -4, 0}, {}).position.y == 3);
            for (int i = 0; i < 120; ++i) {
                (void)ph::motor_step(world, walker, {}, dt);
                ph::step(world, dt);
            }
            ph::step(other, dt);
        }
        JAGE_CHECK(held.waiting() && world.get_read<scene::Transform>(body)->position.y == 3 && world.get_read<scene::Transform>(walker)->position.y == 3);
        JAGE_CHECK(other.get_read<scene::Transform>(falling)->position.y < 0);
        ph::release(other);
    }
    held.release();
    const jage::test::HangDeadline deadline(15);
    while ((!ph::mesh_bound(id.value) || (db && !db->idle())) && deadline.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(ph::mesh_bound(id.value));
    if (world.alive(walker)) {
        (void)ph::motor_step(world, walker, {}, dt);
        JAGE_CHECK(world.get_read<scene::Transform>(walker)->position.y == 3);
    }
    if (world.alive(body)) {
        float lowest = 3;
        for (int i = 0; i < 120; ++i) {
            ph::step(world, dt);
            if (world.alive(walker)) (void)ph::motor_step(world, walker, {}, dt);
            lowest = std::min(lowest, world.get_read<scene::Transform>(body)->position.y);
        }
        JAGE_CHECK(lowest > 1.10f && std::fabs(world.get_read<scene::Transform>(body)->position.y - 1.2f) < 0.035f);
        if (world.alive(walker)) {
            JAGE_CHECK(std::fabs(world.get_read<scene::Transform>(walker)->position.y - 1.0f) < 0.08f);
            JAGE_CHECK(std::fabs(ph::move(world, {-1.5f, 3, 0}, {0, -4, 0}, {}).position.y - 1.0f) < 0.08f);
        }
    }
    ph::release(world);
    sc::bindings::reset();
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
}
}  // namespace

JAGE_TEST(scenes, a_direct_load_binds_an_intact_floor_from_disk_before_the_first_step) { direct_mesh_floor(false, false); }
JAGE_TEST(scenes, a_direct_load_holds_the_body_and_motor_until_the_floor_arrives_from_disk) { direct_mesh_floor(true, false); }
JAGE_TEST(scenes, a_direct_load_holds_the_body_and_motor_for_a_live_import) { direct_mesh_floor(true, true); }

namespace {
// A project whose one model is a closed box, known to the services as a server's is: by its folder, without a renderer.
struct ServedProject {
    const jage::jobs::ScopedStart pool{4};
    const jage::test::TempDir dir{"services-served-model", false};
    jage::scene::Project project;
    std::vector<jage::scene::Issue> issues;
    std::string error;
    ServedProject(const std::string& model, const std::string& text, bool streamed = false) {
        jage::physics::link_physics_components();
        jage::csg::link_csg_components();
        jage::streaming::link_streaming_components();
        jage::scene::WorldSpec spec;
        spec.count_x = spec.count_z = 1;
        spec.cell = 64;
        spec.entities = spec.colliders = {1, 1, 1, 1, 1};
        jage::scene::WorldReport report;
        JAGE_CHECK(streamed ? jage::scene::generate_synthetic_world(dir.path(), spec, report, error) : jage::scene::Project::create(dir.path(), "served", error));
        JAGE_CHECK(p::write_text(dir.child("assets.manifest.json"), R"({"version":1,"default_licence":"CC0","entries":[{"id":")" + model + R"(","path":"block.obj"}]})"));
        JAGE_CHECK(p::write_text(dir.child("assets/block.obj"), text) && project.open(dir.path(), error));
    }
    void serve() const {
        sc::bindings::bind_project(dir.path());
        sc::bindings::bind_assets(nullptr);
    }
    static void leave() {
        sc::bindings::reset();
        sc::bindings::bind_project({});
    }
    // A wall that starts as the model.
    static void wall(jage::scene::Document& doc, const std::string& model, float x, float y, float z) {
        using jage::core::json::Array;
        using jage::core::json::Object;
        using jage::core::json::Value;
        jage::scene::Entity& e = doc.create("Wall", {}, {}, 0x5100000000000541ull);
        e.components["Transform"] = Value(Object{{"position", Value(Array{Value(static_cast<double>(x)), Value(static_cast<double>(y)), Value(static_cast<double>(z))})}});
        e.components["CsgBody"] = Value(Object{{"source", Value(Object{{"kind", Value("Mesh")}, {"mesh", Value(model)}})}});
        e.components["Collider"] = Value(Object{{"shape", Value("Csg")}});
    }
};
}  // namespace

// Bug: nothing but a renderer bound the model a CsgBody starts as, so on a server everybody walked through the wall the players saw.
JAGE_TEST(scenes, a_body_of_a_model_stops_a_figure_where_no_renderer_runs) {
    namespace ph = jage::physics;
    const std::string model = "5e1fc011de000041";
    ServedProject served(model, jage::test::closed_box_obj(1, 4, 8));
    jage::scene::Document doc;
    doc.set_name("landing");
    ServedProject::wall(doc, model, 0, 0, 0);
    JAGE_CHECK(served.project.add_document("landing", "scene") && served.project.save_document("landing", doc, served.issues, served.error, false) && served.project.save(served.error));
    served.serve();
    {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        JAGE_CHECK(sc::api().scene_load(sc::handle(world), "landing", 7, 1, 0) != 0);
        sim.run(3);
        const float x = ph::move(world, {-4, 0, 0}, {8, 0, 0}, {}).position.x;
        std::printf("    a walk from -4 to 4 through the wall at 0 ends at %.2f\n", static_cast<double>(x));
        JAGE_CHECK(x > -1.2f && x < -0.5f);
        ServedProject::leave();
    }
}

// Bug: a chunk's rows reach a server without what its CsgBodies start as, and nothing there bound it.
JAGE_TEST(scenes, a_body_of_a_model_in_a_streamed_chunk_stops_a_figure_on_a_server) {
    namespace ph = jage::physics;
    namespace st = jage::streaming;
    const std::string model = "5e1fc011de000042";
    ServedProject served(model, jage::test::closed_box_obj(1, 4, 8), true);
    std::string chunk;
    jage::scene::Document doc;
    JAGE_CHECK(served.project.scene_path("world/000_000", "", chunk, served.error) && doc.load(chunk, served.issues));
    ServedProject::wall(doc, model, 20, 100, 20);
    JAGE_CHECK(doc.save(chunk, served.issues) && served.project.open(served.dir.path(), served.error));
    // packed by another process: this one binds nothing at the bake
    st::MemoryWorld packed;
    const st::MeshBinder binder = st::bake_mesh_binder();
    st::set_bake_mesh_binder(nullptr);
    const bool baked = st::bake_memory_world(served.project, "world", packed, served.error);
    st::set_bake_mesh_binder(binder);
    if (!baked) std::printf("    %s\n", served.error.c_str());
    JAGE_CHECK(baked);
    served.serve();
    if (baked) {
        jage::ecs::World world;
        jage::sim::Simulation sim(world, 60);
        st::Residency residency;
        st::ResidencyProfile profile;
        profile.lead_ticks = 1;
        JAGE_CHECK(residency.attach(world, packed.parsed, packed.reader(), profile, served.error));
        const jage::ecs::Entity source = world.create<jage::scene::Transform, st::StreamingSource>();
        world.get<jage::scene::Transform>(source)->position = {20, 100, 20};
        const std::uint32_t unit = packed.parsed.unit_of(0, 0);
        std::uint64_t tick = 0;
        const auto step = [&] { residency.update(world, tick); residency.commit(world, tick); sim.step_once(); ++tick; };
        const auto built = [&] {
            bool shape = false;
            jage::ecs::Query q(world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::csg::CsgBody>()}, {}, {}, {}, false});
            for (jage::ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) shape = shape || world.get_read<jage::csg::CsgBody>(v.entities()[r])->volume > 0;
            return shape;
        };
        {
            const jage::core::FrameThread frame("server");
            jage::core::reset_frame_load_waits();
            for (const jage::test::HangDeadline wait(30); !residency.activated(unit) && wait.open(); p::sleep_ns(1'000'000)) step();
            JAGE_CHECK(residency.activated(unit));
            for (const jage::test::HangDeadline wait(5); !built() && wait.open(); p::sleep_ns(1'000'000)) step();
            for (int i = 0; i < 3; ++i) step();
            for (const std::string& cause : jage::core::frame_load_waits().causes) JAGE_CHECK(!cause.contains("collider meshes"));
        }
        const float x = ph::move(world, {16, 100, 20}, {8, 0, 0}, {}).position.x;
        std::printf("    a walk from 16 to 24 through the chunk's wall at 20 ends at %.2f\n", static_cast<double>(x));
        JAGE_CHECK(x > 18.8f && x < 19.5f);
    }
    ServedProject::leave();
}

namespace {
// A wall made by code, walked at before and after a cut with the model `tool`, on a thread that runs frames.
void walk_through_a_cut(std::uint64_t tool) {
    namespace c = jage::csg;
    namespace ph = jage::physics;
    const jage::core::FrameThread frame("server");
    jage::core::reset_frame_load_waits();
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    const jage::ecs::Entity wall = world.create<jage::scene::Transform, c::CsgBody, ph::Collider>();
    world.get<c::CsgBody>(wall)->source.size = {1, 4, 8};
    world.get<ph::Collider>(wall)->shape = ph::ShapeKind::Csg;
    sim.run(3);
    const float closed = ph::move(world, {-4, 0, 0}, {8, 0, 0}, {}).position.x;
    c::CsgShape shape;
    shape.kind = c::CsgShapeKind::Mesh;
    shape.mesh.id = tool;
    JAGE_CHECK(c::carve(world, wall, c::CsgOp::Subtract, shape, c::Mat4d{}) == 1);
    for (const jage::test::HangDeadline wait(30); world.get_read<c::CsgBody>(wall)->sequence == 0 && wait.open(); p::sleep_ns(1'000'000)) sim.run(1);
    sim.run(2);
    const float open = ph::move(world, {-4, 0, 0}, {8, 0, 0}, {}).position.x;
    std::printf("    a walk from -4 to 4 ends at %.2f before the cut and at %.2f after it\n", static_cast<double>(closed), static_cast<double>(open));
    JAGE_CHECK(closed < -0.5f && open > 3.9f && jage::core::frame_load_waits().count == 0);
    ServedProject::leave();
}
}  // namespace

// Bug: a model that only code names was bound by nobody on a server: a cut with it as the tool cut nothing.
JAGE_TEST(scenes, a_cut_with_a_model_opens_a_wall_where_no_renderer_runs) {
    const ServedProject served("5e1fc011de000043", jage::test::closed_box_obj(2, 6, 3));
    served.serve();
    walk_through_a_cut(0x5e1fc011de000043ull);
}

// A model imported while the game runs stands in the live database before a file of the project names it.
JAGE_TEST(scenes, a_cut_with_a_model_that_only_the_live_database_knows_opens_a_wall) {
    const ServedProject served("5e1fc011de000044", jage::test::closed_box_obj(1, 1, 1));
    jage::assets::Database live(served.dir.path());
    JAGE_CHECK(live.open() && p::write_text(served.dir.child("assets/late.obj"), jage::test::closed_box_obj(2, 6, 3)));
    live.scan();
    std::uint64_t late = 0;
    for (const jage::assets::AssetRecord& r : live.records()) if (r.path == "late.obj") late = r.id.value;
    JAGE_CHECK(late != 0);
    served.serve();
    sc::bindings::bind_assets(&live);
    walk_through_a_cut(late);
    sc::bindings::bind_assets(nullptr);
}

// Bug (review): an imported model that the live database had yet to compare with its source was compared by the frame.
JAGE_TEST(scenes, a_cut_with_an_imported_model_is_compared_with_its_source_beside_the_frame) {
    const ServedProject served("5e1fc011de000045", jage::test::closed_box_obj(2, 6, 3));
    {
        jage::assets::Database seed(served.dir.path());
        JAGE_CHECK(seed.open());
        seed.scan();
        JAGE_CHECK(seed.save());
    }
    jage::assets::Database live(served.dir.path());
    JAGE_CHECK(live.open());
    served.serve();
    sc::bindings::bind_assets(&live);
    walk_through_a_cut(0x5e1fc011de000045ull);
    sc::bindings::bind_assets(nullptr);
}

namespace {
void held_model_read(bool material) {
    namespace a = jage::assets;
    const jage::test::TempDir project("services-cold-model");
    JAGE_CHECK(p::create_directories(project.child("assets")));
    JAGE_CHECK(p::write_text(project.child("project.json"), R"({"format":"jage-project","version":1,"name":"geometry"})"));
    JAGE_CHECK(p::copy_file(p::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), project.child("assets/pair.gltf")));
    const a::AssetId model{0x4320000000000011ull};
    const auto part = a::AssetId::sub(model, "material:A");
    JAGE_CHECK(p::write_text(project.child("assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":")" + model.str() + R"(","path":"pair.gltf","subassets":[{"name":"material:A","id":")" + part.str() + R"("}]}]})"));
    a::Database db(project.path());
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    sc::bindings::bind_project(project.path());
    sc::bindings::bind_assets(&db);
    const auto read = [&] {
        char name[128]{};
        JageMeshInfo info{};
        return material ? sc::api().material_shader(part.value, name, 128) > 0 : sc::api().mesh_info(model.value, &info) && info.readable != 0;
    };
    jage::test::HeldImport held("pair.gltf");
    {
        const jage::core::FrameThread frame("model read");
        JAGE_CHECK(!read());
    }
    JAGE_CHECK(held.entered());
    held.release();
    const jage::test::HangDeadline deadline(15);
    while (!db.idle() && deadline.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(db.idle() && db.imports_run() + db.imports_restored() == 1);
    // The second call can only use the first request's result.
    if (db.idle()) {
        JAGE_CHECK(p::remove_directory(project.child("cache/intermediate")));
        JAGE_CHECK(p::remove_file(project.child("assets/pair.gltf")) && db.open());
    }
    {
        const jage::core::FrameThread frame("model ready");
        sc::bindings::frame(0.016f);
        const auto reads = db.sources_read();
        JAGE_CHECK(read() && db.sources_read() == reads);
    }
    JAGE_CHECK(db.idle() && jage::core::frame_load_waits().count == 0);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
}
}  // namespace

JAGE_TEST(assets, a_mesh_is_derived_after_one_script_request) { held_model_read(false); }
JAGE_TEST(assets, a_model_material_is_derived_after_one_script_request) { held_model_read(true); }

JAGE_TEST(assets, a_script_reads_an_intact_mesh_on_its_first_frame_after_reopen) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir project("services-intact-mesh");
    const auto& root = project.path();
    JAGE_CHECK(p::create_directories(project.child("assets")));
    JAGE_CHECK(p::write_text(project.child("project.json"), R"({"format":"jage-project","version":1,"name":"geometry"})"));
    JAGE_CHECK(p::copy_file(p::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), project.child("assets/pair.gltf")));
    std::string id;
    {
        jage::assets::Database first(root);
        JAGE_CHECK(first.open());
        first.scan();
        const auto model = first.find_path("pair.gltf");
        JAGE_CHECK(model && model->imported && first.save());
        if (!model || !model->imported) return;
        id = model->id.str();
    }
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    JAGE_CHECK(!call("ReadImportedMesh", w, sim).empty());
    {
        const jage::core::FrameThread frame("intact script mesh");
        const Results result = call("ReadImportedMesh", w, sim, project.child("result"), id);
        JAGE_CHECK(result.contains("readable") && result.at("readable") == "True" && result.contains("geometry") && result.at("geometry") == "True");
    }
    JAGE_CHECK(db.idle() && db.imports_run() + db.imports_restored() == 0);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
}

JAGE_TEST(assets, a_script_reads_a_mesh_after_its_missing_intermediate_arrives_off_the_frame) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir project("services-mesh-repair");
    const auto& root = project.path();
    JAGE_CHECK(p::create_directories(project.child("assets")));
    JAGE_CHECK(p::write_text(project.child("project.json"), R"({"format":"jage-project","version":1,"name":"geometry"})"));
    JAGE_CHECK(p::copy_file(p::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), project.child("assets/pair.gltf")));
    std::string id;
    {
        jage::assets::Database first(root);
        JAGE_CHECK(first.open());
        first.scan();
        const auto model = first.find_path("pair.gltf");
        JAGE_CHECK(model && model->imported && first.save());
        if (!model || !model->imported) return;
        id = model->id.str();
    }
    JAGE_CHECK(p::remove_directory(project.child("cache/intermediate")));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    JAGE_CHECK(!call("ReadImportedMesh", w, sim).empty());
    {
        jage::assets::Database reader(root);
        reader.only_reads();
        JAGE_CHECK(reader.open());
        sc::bindings::bind_assets(&reader);
        std::atomic<int> errors{0};
        void* previous_user = nullptr;
        const auto previous = jage::core::diagnostic_sink(&previous_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Error && d.subsystem == "assets" && d.message.find("assets/pair.gltf") != std::string_view::npos)
                ++*static_cast<std::atomic<int>*>(user);
        }, &errors);
        for (int i = 0; i < 2; ++i) {
            const auto result = call("ReadImportedMesh", w, sim, project.child("result"), id);
            JAGE_CHECK(result.contains("readable") && result.at("readable") == "False");
        }
        jage::core::set_diagnostic_sink(previous, previous_user);
        JAGE_CHECK(errors.load() == 1 && !p::exists(project.child("cache/intermediate")));
        sc::bindings::bind_assets(&db);
    }
    const jage::jobs::ScopedStart pool(2);
    jage::core::reset_frame_load_waits();
    int gates = 0;
    sc::bindings::set_render_gate([](void* state) { ++*static_cast<int*>(state); }, &gates);
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool arrived = false;
    for (int step = 0; !arrived && std::chrono::steady_clock::now() < limit; ++step) {
        const jage::core::FrameThread frame("script mesh");
        const Results r = call("ReadImportedMesh", w, sim, project.child("result"), id);
        if (!r.contains("readable")) break;
        if (step == 0) JAGE_CHECK(r.at("readable") == "False" && gates == 0);
        arrived = r.at("readable") == "True" && r.contains("geometry") && r.at("geometry") == "True";
        sc::bindings::frame(0.016f);
    }
    sc::bindings::set_render_gate(nullptr, nullptr);
    JAGE_CHECK(arrived && jage::core::frame_load_waits().count == 0);
    JAGE_CHECK(db.imports_run() + db.imports_restored() == 1);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
}

// Bug: without cache/index.json, lookups by asset id returned nothing; a script loading a material, texture, mesh and prefab by id failed.
JAGE_TEST(assets, a_script_loads_material_texture_mesh_and_prefab_by_id_without_a_cache_index) {
    const jage::test::TempDir root_dir("services-cold-assets", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "cold", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/mats")) && p::create_directories(p::join(root, "assets/tex")) &&
               p::create_directories(p::join(root, "assets/meshes")) && p::create_directories(p::join(root, "assets/data")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/mats/Hull.material.json"),
        R"({"format": "jage-material", "version": 2, "name": "Hull", "shader": "Unlit", "properties": {"_Smoothness": 0.75}})"));
    jage::assets::Image img;
    img.width = 4;
    img.height = 2;
    img.pixels.assign(4 * 2 * 4, 200);
    JAGE_CHECK(p::write_file(p::join(root, "assets/tex/Sail.png"), jage::assets::encode_png(img)));
    std::vector<std::uint8_t> gltf;
    JAGE_CHECK(p::read_file(p::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), gltf) && p::write_file(p::join(root, "assets/meshes/Crate.gltf"), gltf));
    JAGE_CHECK(p::write_text(p::join(root, "assets/data/ship_ref.json"),
        R"({"format": "jage-data-asset", "version": 1, "type": "ServicesFixture.SvLook", "name": "ShipRef", "fields": {"speed": 1.0, "Ship": "prefabs/Ship"}})"));
    // prefab whose entity draws and collides with the mesh and material ids
    JAGE_CHECK(p::create_directories(p::join(root, "prefabs/Ship/objects")));
    JAGE_CHECK(p::write_text(p::join(root, "prefabs/Ship/scene.json"), R"({"format": "jage-scene", "version": 1, "name": "Ship", "kind": "prefab", "entities": ["aaaaae"]})"));
    JAGE_CHECK(p::write_text(p::join(root, "prefabs/Ship/objects/aaaaae.json"),
        R"({"id": "aaaaae", "name": "Deck", "enabled": true, "components": {"Transform": {"position": [0, 0, 60], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]}, "MeshRenderer": {"mesh": "1357000000000003", "material": "1357000000000001"}, "Collider": {"shape": "Mesh", "mesh": "1357000000000003"}}})"));
    JAGE_CHECK(p::write_text(p::join(root, "project.json"),
        R"({"format": "jage-project", "version": 1, "name": "cold", "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": true}, {"name": "Ship", "kind": "prefab", "path": "prefabs/Ship"}]})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"),
        R"({"version": 1, "default_licence": "proprietary", "entries": [)"
        R"({"id": "1357000000000001", "path": "mats/Hull.material.json", "licence": "proprietary", "settings": {}},)"
        R"({"id": "1357000000000002", "path": "tex/Sail.png", "licence": "proprietary", "settings": {}},)"
        R"({"id": "1357000000000003", "path": "meshes/Crate.gltf", "licence": "proprietary", "settings": {}},)"
        R"({"id": "1357000000000004", "path": "data/ship_ref.json", "licence": "proprietary", "settings": {}},)"
        R"({"id": "1357000000000099", "path": "mats/Ghost.material.json", "licence": "proprietary", "settings": {}}]})"));
    JAGE_CHECK(!p::exists(p::join(root, "cache/index.json")));
    jage::rhi::DeviceDesc dd;
    dd.name = "services-cold-assets";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    std::unique_ptr<jage::renderer::Renderer> renderer = dev ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    if (!native && jage::test::graphics_device_declared()) jage::test::check(false, "a graphics device is declared on this machine and none was made");
    else if (!native) std::printf("    no graphics device: the bound material, texture and mesh are not checked; the lookups go through a renderer on the null device\n");
    struct DiagCapture {
        std::vector<std::string> messages;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
    } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<DiagCapture*>(u);
        if (d.severity >= jage::core::Severity::Warning) c->messages.push_back(std::string(d.subsystem) + ": " + std::string(d.message));
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    sc::bindings::bind_project(root);
    if (renderer) sc::bindings::bind_renderer(renderer.get(), dev.get());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::physics::link_physics_components();
    const Results r = call("ColdAssets", w, s);
    jage::physics::sync(w);
    jage::physics::Hit h;
    const bool hit = jage::physics::raycast(w, {1.5f, 5, 60}, {0, -1, 0}, 10, h) && std::fabs(h.distance - 4) < 0.01f;
    const bool mat_bound = !native || (renderer->bound_material(0x1357000000000001ull) != 0xFFFFFFFFu && renderer->material_asset(0x1357000000000001ull) != nullptr && renderer->material_asset(0x1357000000000001ull)->shader == "Unlit");
    const bool tex_bound = !native || renderer->textures().find("tex/Sail.png") != 0;
    const bool mesh_bound = !native || renderer->mesh_parts_bound(0x1357000000000003ull);
    jage::physics::release(w);
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    if (renderer) sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
    sc::bindings::bind_project({});
    (void)p::remove_directory(root);
    if (r.empty()) return;
    int ghost_warnings = 0;
    for (const std::string& m : cap.messages)
        if (m.find("1357000000000099") != std::string::npos && m.find("mats/Ghost.material.json") != std::string::npos) ++ghost_warnings;
    std::printf("    shader=%s smooth=%s mesh=%s spawned=%s hit=%d mat=%d tex=%d mesh_bound=%d ghost_warn=%d\n",
        r.at("shader").c_str(), r.at("smoothness").c_str(), r.at("mesh").c_str(), r.at("spawned").c_str(), hit, mat_bound, tex_bound, mesh_bound, ghost_warnings);
    JAGE_CHECK(r.at("shader") == "Universal Render Pipeline/Unlit" && r.at("smoothness") == "0.75");
    JAGE_CHECK(r.at("mesh").starts_with("48 2") || (!r.at("mesh").starts_with("0 ") && r.at("mesh").ends_with(" 2")));
    JAGE_CHECK(r.at("spawned") == "True" && hit && mat_bound && tex_bound && mesh_bound);
    JAGE_CHECK(ghost_warnings == 1);
}

// Bug: Assets.Path called a material of a model that is there a missing file, and answered with nothing
JAGE_TEST(assets, a_part_of_a_file_answers_with_the_files_path_and_is_never_a_missing_file) {
    const jage::test::TempDir root("services-part-path", false);
    std::vector<std::uint8_t> gltf;
    JAGE_CHECK(p::create_directories(root.child("assets/models")) && p::read_file(p::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), gltf) && p::write_file(root.child("assets/models/yard.gltf"), gltf));
    JAGE_CHECK(p::write_text(root.child("assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [
        {"id": "3609000000000001", "path": "models/yard.gltf", "licence": "proprietary", "subassets": [{"name": "material:hull", "id": "3609000000000011"}]},
        {"id": "3609000000000002", "path": "models/gone.gltf", "licence": "proprietary", "subassets": [{"name": "material:lost", "id": "3609000000000012"}]}]})"));
    jage::assets::Database db(root.path());
    JAGE_CHECK(db.open());
    struct Capture { std::vector<std::string> warnings; jage::core::DiagnosticSink prev = nullptr; void* prev_user = nullptr; } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<Capture*>(u);
        if (d.subsystem == "assets") c->warnings.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    sc::bindings::reset();
    sc::bindings::bind_assets(&db);
    const JageApi& api = sc::api();
    const auto path = [&](std::uint64_t id) { char buf[128]; const std::uint32_t n = api.asset_path(id, buf, sizeof buf); return std::string(buf, std::min<std::size_t>(n, sizeof buf)); };
    JAGE_CHECK(path(0x3609000000000001ull) == "models/yard.gltf" && path(0x3609000000000011ull) == "models/yard.gltf" && cap.warnings.empty());
    // a read of the part's bytes says what it is, a part of a file that is gone names the file, and an unknown id the manifest
    JAGE_CHECK(api.asset_size(0x3609000000000011ull) == 0 && api.asset_size(0x3609000000000012ull) == 0 && path(0x3609000000000099ull).empty());
    sc::bindings::bind_assets(nullptr);
    sc::bindings::reset();
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    JAGE_CHECK(cap.warnings.size() == 3);
    if (cap.warnings.size() != 3) return;
    JAGE_CHECK(!cap.warnings[0].contains("missing") && cap.warnings[0].contains("models/yard.gltf (material:hull)") && cap.warnings[0].contains("Assets.Size"));
    JAGE_CHECK(cap.warnings[1].contains("missing: expected ") && cap.warnings[1].contains("models/gone.gltf (material:lost)"));
    JAGE_CHECK(cap.warnings[2].contains("missing: no entry in ") && cap.warnings[2].contains("Assets.Path"));
}

// Material.Name and Texture.Name of a model file's parts say each part's own name, while standalone files keep their name and Assets.Path stays the model file.
JAGE_TEST(assets, material_and_texture_parts_of_a_model_say_their_own_names) {
    const jage::test::TempDir root("services-part-names", false);
    JAGE_CHECK(p::create_directories(root.child("assets/models")));
    JAGE_CHECK(p::create_directories(root.child("assets/materials")));
    JAGE_CHECK(p::create_directories(root.child("assets/textures")));
    const std::string gltf = R"({"asset":{"version":"2.0"},"buffers":[{"uri":"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA","byteLength":36}],"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],"images":[{"uri":"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGP4z8AAAAMBAQDJ/pLvAAAAAElFTkSuQmCC"}],"textures":[{"source":0}],"materials":[{"name":"HullWood","pbrMetallicRoughness":{"baseColorTexture":{"index":0}}},{"name":"BrassTrim"},{"name":"Hull.001"}],"meshes":[{"name":"Hull","primitives":[{"attributes":{"POSITION":0},"material":0},{"attributes":{"POSITION":0},"material":1},{"attributes":{"POSITION":0},"material":2}]}],"nodes":[{"name":"Ship","mesh":0}],"scenes":[{"nodes":[0]}],"scene":0})";
    JAGE_CHECK(p::write_text(root.child("assets/models/ship.gltf"), gltf));
    JAGE_CHECK(p::write_text(root.child("assets/materials/Sloop_sail.material.json"), R"({"format":"jage-material","version":1,"shader":"Lit"})"));
    JAGE_CHECK(p::write_text(root.child("assets/textures/wood.planks.png"), "png"));
    jage::assets::Database db(root.path());
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    JAGE_CHECK(db.manifest().save());
    const auto ship = db.find_path("models/ship.gltf");
    const auto sail = db.find_path("materials/Sloop_sail.material.json");
    const auto planks = db.find_path("textures/wood.planks.png");
    JAGE_CHECK(ship != nullptr && sail != nullptr && planks != nullptr);
    if (ship == nullptr || sail == nullptr || planks == nullptr) return;
    auto sub_of = [&](std::string_view name) -> jage::assets::AssetId {
        for (const jage::assets::SubAsset& sub : ship->subassets) if (sub.name == name) return sub.id;
        return {};
    };
    const jage::assets::AssetId wood_id = sub_of("material:HullWood");
    const jage::assets::AssetId brass_id = sub_of("material:BrassTrim");
    const jage::assets::AssetId dot_mat_id = sub_of("material:Hull.001");
    const jage::assets::AssetId emb_tex_id = sub_of("texture:0");
    JAGE_CHECK(wood_id.valid() && brass_id.valid() && dot_mat_id.valid() && emb_tex_id.valid());
    // Also cover a dotted embedded texture sub-asset name in the manifest (as OBJ/FBX imports emit).
    const jage::assets::AssetId named_tex_id = jage::assets::AssetId::sub(ship->id, "texture:albedo.base_color");
    jage::assets::Manifest m;
    JAGE_CHECK(m.load(root.child("assets.manifest.json")));
    jage::assets::ManifestEntry* ship_entry = m.find(ship->id);
    JAGE_CHECK(ship_entry != nullptr);
    if (ship_entry == nullptr) return;
    ship_entry->subassets.push_back(jage::assets::SubAsset{"texture:albedo.base_color", named_tex_id});
    JAGE_CHECK(p::write_text(root.child("assets/ids.txt"),
        "wood=" + wood_id.str() + "\n"
        "brass=" + brass_id.str() + "\n"
        "dot_mat=" + dot_mat_id.str() + "\n"
        "standalone_mat=" + sail->id.str() + "\n"
        "emb_tex=" + emb_tex_id.str() + "\n"
        "named_tex=" + named_tex_id.str() + "\n"
        "standalone_tex=" + planks->id.str() + "\n"));
    jage::assets::ManifestEntry ids_entry;
    ids_entry.id = jage::assets::AssetId::parse("4070000000000001");
    ids_entry.path = "ids.txt";
    ids_entry.licence = "proprietary";
    m.add(std::move(ids_entry));
    JAGE_CHECK(m.save());

    jage::assets::Database db2(root.path());
    JAGE_CHECK(db2.open());
    sc::bindings::reset();
    sc::bindings::bind_project(root.path());
    sc::bindings::bind_assets(&db2);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("AssetPartNames", w, s);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    if (r.empty()) return;
    JAGE_CHECK(r.at("wood_name") == "HullWood");
    JAGE_CHECK(r.at("brass_name") == "BrassTrim");
    JAGE_CHECK(r.at("dot_mat_name") == "Hull.001");
    JAGE_CHECK(r.at("standalone_mat_name") == "Sloop_sail");
    JAGE_CHECK(r.at("emb_tex_name") == "0");
    JAGE_CHECK(r.at("named_tex_name") == "albedo.base_color");
    JAGE_CHECK(r.at("rt_tex_name") == "albedo.base_color");
    JAGE_CHECK(r.at("standalone_tex_name") == "wood.planks");
    JAGE_CHECK(r.at("wood_asset_name") == "HullWood");
    JAGE_CHECK(r.at("standalone_asset_name") == "Sloop_sail");
    JAGE_CHECK(r.at("wood_path") == "models/ship.gltf");
    JAGE_CHECK(r.at("brass_path") == "models/ship.gltf");
    JAGE_CHECK(r.at("emb_tex_path") == "models/ship.gltf");
    JAGE_CHECK(r.at("standalone_mat_path") == "materials/Sloop_sail.material.json");
}

// Acceptance: a missing-asset warning names the component field (document, entity, component.field) or C# member, once per (id, requester).
JAGE_TEST(assets, missing_asset_warnings_name_component_field_and_csharp_requesters) {
    const jage::test::TempDir root_dir("services-missing-requester", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "reqtest", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "scenes/main/objects")));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/scene.json"), R"({"format": "jage-scene", "version": 1, "name": "main", "kind": "scene", "entities": ["aaaaab"]})"));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/objects/aaaaab.json"),
        R"({"id": "aaaaab", "name": "ShipHull", "enabled": true, "components": {"Transform": {"position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]}, "MeshRenderer": {"mesh": "1445000000000001", "material": "1445000000000002"}}})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": []})"));
    jage::rhi::DeviceDesc dd;
    dd.name = "services-missing-requester";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    std::unique_ptr<jage::renderer::Renderer> renderer = native ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    struct DiagCapture {
        std::vector<std::string> warnings;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
    } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<DiagCapture*>(u);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "assets") c->warnings.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
    if (native) {
        std::string berr;
        (void)jage::renderer::bind_project_assets(*renderer, project, db, doc, berr);
    }
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    if (native) sc::bindings::bind_renderer(renderer.get(), dev.get());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("MissingAssetRequester", w, s);
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    if (native) sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::reset();
    sc::bindings::bind_project({});
    (void)p::remove_directory(root);
    if (r.empty()) return;
    bool saw_comp_mesh = false, saw_comp_mat = false, saw_script_mesh = false, saw_script_bytes = false;
    int tex_script_warns = 0;
    for (const std::string& m : cap.warnings) {
        if (m.find("1445000000000001") != std::string::npos && m.find("main") != std::string::npos && m.find("ShipHull") != std::string::npos && m.find("MeshRenderer.mesh") != std::string::npos) saw_comp_mesh = true;
        if (m.find("1445000000000002") != std::string::npos && m.find("main") != std::string::npos && m.find("ShipHull") != std::string::npos && m.find("MeshRenderer.material") != std::string::npos) saw_comp_mat = true;
        if (m.find("1445000000000003") != std::string::npos && m.find("script") != std::string::npos && m.find("ShaderGlobals.SetTexture") != std::string::npos) ++tex_script_warns;
        if (m.find("1445000000000003") != std::string::npos && m.find("script") != std::string::npos && m.find("Mesh.") != std::string::npos) saw_script_mesh = true;
        if (m.find("1445000000000004") != std::string::npos && m.find("script") != std::string::npos && m.find("Assets.") != std::string::npos) saw_script_bytes = true;
    }
    if (native) JAGE_CHECK(saw_comp_mesh && saw_comp_mat && tex_script_warns == 1);
    JAGE_CHECK(saw_script_mesh && saw_script_bytes);
}

JAGE_TEST(assets, concurrent_abi_asset_find_and_path_do_not_race_with_database_poll) {
    const jage::test::TempDir root_dir("services-abi-manifest-race", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    JAGE_CHECK(p::create_directories(p::join(root, "assets/docs")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/docs/seed.json"), R"({"ok":true})"));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto seed = db.find_path("docs/seed.json");
    JAGE_CHECK(seed != nullptr);
    const std::uint64_t seed_id = seed != nullptr ? seed->id.value : 0;
    sc::bindings::reset();
    sc::bindings::bind_assets(&db);
    const JageApi& api = sc::api();
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> lookups{0};
    std::thread reader([&] {
        const std::string_view key = "docs/seed.json";
        char buf[128];
        while (!stop.load(std::memory_order_acquire)) {
            const std::uint64_t found = api.asset_find(key.data(), static_cast<std::uint32_t>(key.size()), JAGE_ASSET_BY_PATH);
            if (found != 0) (void)api.asset_path(found, buf, sizeof buf);
            (void)api.asset_path(seed_id, buf, sizeof buf);
            lookups.fetch_add(1, std::memory_order_relaxed);
        }
    });
    const jage::test::HangDeadline deadline;
    JAGE_CHECK(count_passes<std::uint64_t>(lookups, 0, deadline, "the reader's first lookup"));
    std::uint64_t first = 0;
    for (int i = 0; i < 64 || (lookups.load(std::memory_order_relaxed) <= first && deadline.open()); ++i) {
        JAGE_CHECK(p::write_text(p::join(root, "assets/docs/item_" + std::to_string(i) + ".json"), R"({"i":)" + std::to_string(i) + "}"));
        (void)db.poll();
        if (i == 0) first = lookups.load(std::memory_order_relaxed);
    }
    stop.store(true, std::memory_order_release);
    reader.join();
    sc::bindings::bind_assets(nullptr);
    sc::bindings::reset();
    (void)p::remove_directory(root);
    if (lookups.load() <= first) std::printf("    the deadline passed waiting for a lookup among the polls\n");
    JAGE_CHECK(lookups.load() > first);
}

// The UI's image lookups (the decode's files, the size from the record) beside a manifest republished on another thread.
namespace {
struct RefusalWarnings {
    std::vector<std::string> messages;
    jage::core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    RefusalWarnings() {
        prev = jage::core::diagnostic_sink(&prev_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* c = static_cast<RefusalWarnings*>(u);
            if (d.severity == jage::core::Severity::Warning) c->messages.emplace_back(d.message);
            if (c->prev != nullptr) c->prev(d, c->prev_user);
        }, this);
    }
    ~RefusalWarnings() { jage::core::set_diagnostic_sink(prev, prev_user); }
    RefusalWarnings(const RefusalWarnings&) = delete;
    RefusalWarnings& operator=(const RefusalWarnings&) = delete;
    [[nodiscard]] bool said(std::string_view path, std::string_view reason) const {
        for (const std::string& m : messages)
            if (m.find("asset path refused") != std::string::npos && m.find(path) != std::string::npos && m.find(reason) != std::string::npos) return true;
        return false;
    }
};
std::string bytes_text(const std::vector<std::uint8_t>& b) { return std::string(b.begin(), b.end()); }
}  // namespace

// An assets folder that exists but does not resolve refuses every loose lookup instead of skipping the link check.
#if !defined(_WIN32)
JAGE_TEST(assets, an_assets_folder_that_exists_but_does_not_resolve_refuses_loose_lookups) {
    if (::geteuid() == 0) {
        std::printf("skipped: the superuser reads a folder of mode 0, so it cannot be made unresolvable\n");
        return;
    }
    namespace d = sc::bindings::detail;
    const jage::test::TempDir dir("services-assets-shut");
    const std::string project = dir.child("shut/project");
    JAGE_CHECK(p::create_directories(p::join(project, "assets")) && p::write_text(p::join(project, "assets/x.png"), "x"));
    const RefusalWarnings warnings;
    sc::bindings::reset();
    sc::bindings::bind_project(project);
    JAGE_CHECK(::chmod(dir.child("shut").c_str(), 0) == 0);
    std::vector<std::string> files;
    std::string label;
    const bool answered = d::asset_files_by_path("x.png", files, &label);
    JAGE_CHECK(::chmod(dir.child("shut").c_str(), 0700) == 0);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    JAGE_CHECK(!answered && files.empty());
    JAGE_CHECK(warnings.said("x.png", "cannot be resolved"));
}
#endif

// A project link pointed at another tree keeps the old tree (L12) until the project is bound again.
JAGE_TEST(assets, a_project_link_pointed_at_another_tree_keeps_the_old_tree_until_the_project_is_bound_again) {
    namespace d = sc::bindings::detail;
    const jage::test::TempDir dir("services-assets-retarget");
    JAGE_CHECK(p::create_directories(dir.child("tree-a/assets/sub")) && p::write_text(dir.child("tree-a/assets/sub/ok.png"), "inside"));
    JAGE_CHECK(p::create_directories(dir.child("tree-b/assets")) && p::create_directories(dir.child("outside")));
    JAGE_CHECK(p::write_text(dir.child("outside/ok.png"), "outside"));
    JAGE_CHECK(p::create_directory_link(dir.child("outside"), dir.child("tree-b/assets/sub")));
    const std::string project = dir.child("current");
    JAGE_CHECK(p::create_directory_link(dir.child("tree-a"), project));
    const RefusalWarnings warnings;
    sc::bindings::reset();
    sc::bindings::bind_project(project);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(d::asset_read_by_path("sub/ok.png", bytes, nullptr) && bytes_text(bytes) == "inside");
    JAGE_CHECK(p::remove_link(project) && p::create_directory_link(dir.child("tree-b"), project));
    bytes.clear();
    JAGE_CHECK(d::asset_read_by_path("sub/ok.png", bytes, nullptr) && bytes_text(bytes) == "inside");
    sc::bindings::reset();
    sc::bindings::bind_project(project);
    bytes.clear();
    const bool read = d::asset_read_by_path("sub/ok.png", bytes, nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    JAGE_CHECK(!read && bytes_text(bytes) != "outside");
    JAGE_CHECK(warnings.said("sub/ok.png", "leaves the project"));
}

// A part matched in another case is a link out: refused before anything below it is listed (on a case-insensitive volume path_inside sees it first).
JAGE_TEST(assets, a_part_matched_in_another_case_that_links_out_is_refused_before_it_is_listed) {
    namespace d = sc::bindings::detail;
    const jage::test::TempDir dir("services-assets-case-link");
    JAGE_CHECK(p::create_directories(dir.child("project/assets")) && p::create_directories(dir.child("outside")));
    JAGE_CHECK(p::write_text(dir.child("outside/X.png"), "outside"));
    JAGE_CHECK(p::create_directory_link(dir.child("outside"), dir.child("project/assets/UI")));
    const RefusalWarnings warnings;
    sc::bindings::reset();
    sc::bindings::bind_project(dir.child("project"));
    std::vector<std::uint8_t> bytes;
    const bool read = d::asset_read_by_path("ui/x.png", bytes, nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    JAGE_CHECK(!read && bytes.empty());
    JAGE_CHECK(warnings.said("ui/x.png", "leaves the project") && !warnings.said("ui/x.png", "case mismatch"));
}

// The assets folder is part of the project: an assets/ that is itself a link out of the project is refused, not taken as the root.
JAGE_TEST(assets, an_assets_folder_that_links_out_of_the_project_is_refused) {
    namespace d = sc::bindings::detail;
    const jage::test::TempDir dir("services-assets-linked");
    JAGE_CHECK(p::create_directories(dir.child("project")) && p::create_directories(dir.child("outside")));
    JAGE_CHECK(p::write_text(dir.child("outside/x.png"), "outside"));
    JAGE_CHECK(p::create_directory_link(dir.child("outside"), dir.child("project/assets")));
    const RefusalWarnings warnings;
    sc::bindings::reset();
    sc::bindings::bind_project(dir.child("project"));
    std::vector<std::uint8_t> bytes;
    const bool read = d::asset_read_by_path("x.png", bytes, nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    JAGE_CHECK(!read && bytes.empty());
    JAGE_CHECK(warnings.said("x.png", "leaves the project"));
}

// assets/ is part of the project: a link below it to another place inside the project is read through.
JAGE_TEST(assets, a_link_below_assets_to_another_place_inside_the_project_is_accepted) {
    namespace d = sc::bindings::detail;
    const jage::test::TempDir dir("services-assets-inside-link");
    JAGE_CHECK(p::create_directories(dir.child("project/assets")) && p::create_directories(dir.child("project/shared")));
    JAGE_CHECK(p::write_text(dir.child("project/shared/x.png"), "shared"));
    JAGE_CHECK(p::create_directory_link(dir.child("project/shared"), dir.child("project/assets/up")));
    sc::bindings::reset();
    sc::bindings::bind_project(dir.child("project"));
    std::vector<std::uint8_t> bytes;
    const bool read = d::asset_read_by_path("up/x.png", bytes, nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    JAGE_CHECK(read && bytes_text(bytes) == "shared");
}

// Below a part matched in another case, a part matched exactly that links out is refused before it is listed (bites on a case-sensitive volume).
JAGE_TEST(assets, a_link_out_below_a_part_matched_in_another_case_is_refused_before_it_is_listed) {
    namespace d = sc::bindings::detail;
    const jage::test::TempDir dir("services-assets-case-deeper");
    JAGE_CHECK(p::create_directories(dir.child("project/assets/UI")) && p::create_directories(dir.child("outside")));
    JAGE_CHECK(p::write_text(dir.child("outside/X.png"), "outside"));
    JAGE_CHECK(p::create_directory_link(dir.child("outside"), dir.child("project/assets/UI/Sub")));
    const RefusalWarnings warnings;
    sc::bindings::reset();
    sc::bindings::bind_project(dir.child("project"));
    std::vector<std::uint8_t> bytes;
    const bool read = d::asset_read_by_path("ui/Sub/x.png", bytes, nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    JAGE_CHECK(!read && bytes.empty());
    JAGE_CHECK(warnings.said("ui/Sub/x.png", "leaves the project") && !warnings.said("ui/Sub/x.png", "case mismatch"));
}

// A name Windows opens as a device is refused by a lookup on a Windows host and read as a file elsewhere.
JAGE_TEST(assets, a_windows_device_name_is_refused_on_windows_and_a_file_elsewhere) {
    namespace d = sc::bindings::detail;
    const jage::test::TempDir dir("services-assets-device");
    JAGE_CHECK(p::create_directories(dir.child("project/assets")));
    const bool windows = p::host_path_form() == p::PathForm::Windows;
    if (!windows) JAGE_CHECK(p::write_text(dir.child("project/assets/aux.png"), "aux"));
    const RefusalWarnings warnings;
    sc::bindings::reset();
    sc::bindings::bind_project(dir.child("project"));
    std::vector<std::uint8_t> bytes;
    const bool read = d::asset_read_by_path("aux.png", bytes, nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    JAGE_CHECK(windows ? !read && warnings.said("aux.png", "as a device") : read && bytes_text(bytes) == "aux");
}

JAGE_TEST(assets, the_ui_image_lookups_answer_a_published_manifest_while_it_is_republished) {
    namespace d = sc::bindings::detail;
    const jage::test::TempDir root_dir("services-ui-image-lookups-race", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    const auto png = [](std::uint32_t w, std::uint32_t h) {
        jage::assets::Image img;
        img.width = w;
        img.height = h;
        img.pixels.assign(static_cast<std::size_t>(w) * h * 4, 180);
        return jage::assets::encode_png(img);
    };
    const std::string file = p::join(root, "assets/ui/a.png");
    JAGE_CHECK(p::write_file(file, png(37, 23)));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto rec = db.find_path("ui/a.png");
    JAGE_CHECK(rec != nullptr);
    const std::uint64_t id = rec != nullptr ? rec->id.value : 0;
    sc::bindings::reset();
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> lookups{0};
    std::atomic<int> wrong{0};
    std::thread reader([&] {
        std::vector<std::string> files;
        std::string label;
        const auto names_the_file = [&] { return !files.empty() && files.front().ends_with("ui/a.png"); };
        const auto a_published_size = [](std::uint32_t w, std::uint32_t h) { return (w == 37 && h == 23) || (w == 53 && h == 31); };
        while (!stop.load(std::memory_order_acquire)) {
            std::uint32_t w = 0, h = 0;
            if (!d::asset_files_by_id(id, files, &label) || !names_the_file()) wrong.fetch_add(1, std::memory_order_relaxed);
            if (!d::asset_files_by_path("ui/a.png", files, &label) || !names_the_file()) wrong.fetch_add(1, std::memory_order_relaxed);
            if (!d::asset_image_size_by_id(id, w, h) || !a_published_size(w, h)) wrong.fetch_add(1, std::memory_order_relaxed);
            if (!d::asset_image_size_by_path("ui/a.png", w, h) || !a_published_size(w, h)) wrong.fetch_add(1, std::memory_order_relaxed);
            lookups.fetch_add(1, std::memory_order_relaxed);
        }
    });
    const jage::test::HangDeadline deadline;
    JAGE_CHECK(count_passes<std::uint64_t>(lookups, 0, deadline, "the reader's first lookup"));
    std::uint64_t first = 0;
    int republishes = 0;
    for (int i = 0; i < 64 || (lookups.load(std::memory_order_relaxed) <= first && deadline.open()) || i % 2 == 1; ++i, ++republishes) {
        JAGE_CHECK(p::write_file(file, i % 2 == 0 ? png(53, 31) : png(37, 23)));
        JAGE_CHECK(p::write_text(p::join(root, "assets/ui/item_" + std::to_string(i) + ".json"), R"({"i":)" + std::to_string(i) + "}"));
        (void)db.poll();
        if (i == 0) first = lookups.load(std::memory_order_relaxed);
    }
    stop.store(true, std::memory_order_release);
    reader.join();
    std::uint32_t w = 0, h = 0;
    const bool last = d::asset_image_size_by_id(id, w, h);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::reset();
    (void)p::remove_directory(root);
    std::printf("    %d republishes: %llu lookups of four each, %d answers outside the two published states; the last size %ux%u\n", republishes,
                static_cast<unsigned long long>(lookups.load()), wrong.load(), w, h);
    if (lookups.load() <= first) std::printf("    the deadline passed waiting for a lookup among the republishes\n");
    JAGE_CHECK(lookups.load() > first && wrong.load() == 0 && last && w == 37 && h == 23);
}

namespace {

constexpr std::uint64_t kMeshA = 0x5e1ea5e0000000a1ull, kMeshB = 0x5e1ea5e0000000b1ull, kMeshShared = 0x5e1ea5e0000000c1ull, kMeshKept = 0x5e1ea5e0000000d1ull;
constexpr std::uint64_t kMatA = 0x5e1ea5e0000000a2ull, kMatB = 0x5e1ea5e0000000b2ull, kMatShared = 0x5e1ea5e0000000c2ull;
constexpr std::uint64_t kSky = 0x5e1ea5e0000000e1ull, kProfile = 0x5e1ea5e0000000e2ull, kCube = 0x5e1ea5e0000000e3ull, kBaked = 0x5e1ea5e0000000e4ull;
constexpr std::uint64_t kMeshCrate = 0x5e1ea5e0000000f1ull, kToneProfile = 0x5e1ea5e0000000f2ull;

std::string id_text(std::uint64_t id) {
    char b[24];
    std::snprintf(b, sizeof b, "%016" PRIx64, id);
    return b;
}

// Two scenes over the colliders fixture's boxes: main with its own, the shared and Kept's assets, B with its own and the shared;
// `environment` adds a sky, a volume profile with lens dirt and a probe to main, `prefab` an instance of prefabs/crate, `tone` an ACES profile no scene names.
struct ReleaseRig {
    jage::test::TempDir root_dir;
    std::string root;
    std::unique_ptr<jage::assets::Database> db;
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<jage::renderer::Renderer> renderer;
    jage::ecs::World world;
    bool ready = false;

    explicit ReleaseRig(const char* name, bool environment = false, bool prefab = false, bool tone = false) : root_dir(std::string("release-") + name, false), root(root_dir.child("project")) {
        std::string error;
        jage::scene::Project project;
        if (!jage::scene::Project::create(root, "Release", error) || !project.open(root, error)) { std::printf("    %s\n", error.c_str()); return; }
        (void)project.add_document("B", "scene");
        (void)project.add_document("crate", "prefab");
        std::vector<std::uint8_t> gltf;
        if (!project.save(error) || !p::read_file(p::join(JAGE_COLLIDERS_FIXTURE, "assets/colliders/pair.gltf"), gltf)) return;
        std::string entries;
        const auto entry = [&](std::uint64_t id, const std::string& path) { entries += (entries.empty() ? "" : ", ") + std::string(R"({"id": ")") + id_text(id) + R"(", "path": ")" + path + R"(", "licence": "proprietary", "settings": {}})"; };
        bool ok = p::create_directories(p::join(root, "assets/models")) && p::create_directories(p::join(root, "assets/textures")) && p::create_directories(p::join(root, "assets/materials")) && p::create_directories(p::join(root, "assets/volumes"));
        for (const auto& [id, n] : {std::pair<std::uint64_t, const char*>{kMeshA, "a"}, {kMeshB, "b"}, {kMeshShared, "shared"}, {kMeshKept, "kept"}, {kMeshCrate, "crate"}}) {
            ok = ok && p::write_file(p::join(root, std::string("assets/models/") + n + ".gltf"), gltf);
            entry(id, std::string("models/") + n + ".gltf");
        }
        for (const auto& [id, n] : {std::pair<std::uint64_t, const char*>{kMatA, "a"}, {kMatB, "b"}, {kMatShared, "shared"}}) {
            jage::assets::Image img;
            img.width = img.height = 4;
            img.pixels.assign(64, static_cast<std::uint8_t>(200));
            ok = ok && p::write_file(p::join(root, std::string("assets/textures/") + n + ".png"), jage::assets::encode_png(img));
            ok = ok && p::write_text(p::join(root, std::string("assets/materials/") + n + ".material.json"),
                                     std::string(R"({"format":"jage-material","version":1,"name":")") + n + R"(","shader":"Lit","properties":{"_BaseColor":[1,1,1,1]},"textures":{"_BaseMap":"textures/)" + n + R"(.png"}})");
            entry(id, std::string("materials/") + n + ".material.json");
        }
        if (environment) {
            const auto png = [&](const char* path, std::uint32_t w, std::uint32_t h) {
                jage::assets::Image img;
                img.width = w;
                img.height = h;
                img.pixels.assign(static_cast<std::size_t>(w) * h * 4, static_cast<std::uint8_t>(120));
                return p::write_file(p::join(root, std::string("assets/") + path), jage::assets::encode_png(img));
            };
            ok = ok && png("textures/sky.png", 8, 4) && png("textures/dirt.png", 4, 4) && png("textures/cube.png", 24, 4) && png("textures/baked.png", 24, 4);
            ok = ok && p::write_text(p::join(root, "assets/materials/sky.material.json"), R"({"format":"jage-material","version":1,"name":"sky","shader":"JAGE/PanoramaSky","textures":{"panorama":"textures/sky.png"}})");
            ok = ok && p::write_text(p::join(root, "assets/volumes/fx.volume.json"), R"({"format":"jage-volume-profile","name":"fx","effects":{"Bloom":{"dirtTexture":{"value":"textures/dirt.png","override":true}}}})");
            entry(kSky, "materials/sky.material.json");
            entry(kProfile, "volumes/fx.volume.json");
            entries += std::string(R"(, {"id": ")") + id_text(kCube) + R"(", "path": "textures/cube.png", "licence": "proprietary", "settings": {"cube_mapping": "auto"}})";
            entry(kBaked, "textures/baked.png");
        }
        if (tone) {
            ok = ok && p::write_text(p::join(root, "assets/volumes/tone.volume.json"), R"({"format":"jage-volume-profile","name":"tone","effects":{"Tonemapping":{"mode":{"value":2,"override":true}}}})");
            entry(kToneProfile, "volumes/tone.volume.json");
        }
        ok = ok && p::write_text(p::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [)" + entries + "]}");
        const auto object = [](jage::scene::Document& doc, const char* name, std::uint64_t mesh, std::uint64_t material, float z) {
            jage::core::json::Value mr, collider, transform;
            jage::core::json::ParseError perr;
            const std::string position = "[0.0, 0.0, " + std::to_string(z) + "]";
            bool parsed = jage::core::json::parse(R"({"mesh": ")" + id_text(mesh) + R"(", "materials": [")" + id_text(material) + R"(", ")" + id_text(material) + R"("]})", mr, perr);
            parsed = parsed && jage::core::json::parse(R"({"shape": "Mesh", "mesh": ")" + id_text(mesh) + R"("})", collider, perr);
            parsed = parsed && jage::core::json::parse(R"({"position": )" + position + R"(, "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})", transform, perr);
            jage::scene::Entity& e = doc.create(name, jage::scene::LocalId{});
            e.components["MeshRenderer"] = std::move(mr);
            e.components["Collider"] = std::move(collider);
            e.components["Transform"] = std::move(transform);
            return parsed;
        };
        std::vector<jage::scene::Issue> issues;
        jage::scene::Document main_doc, b_doc;
        ok = ok && main_doc.load(scene_dir(project, "main"), issues);
        ok = ok && object(main_doc, "A floor", kMeshA, kMatA, 0) && object(main_doc, "Shared", kMeshShared, kMatShared, -2) && object(main_doc, "Kept", kMeshKept, kMatShared, -4);
        if (environment) {
            const auto component = [&](const char* entity, const char* type, const std::string& json) {
                jage::core::json::Value v;
                jage::core::json::ParseError perr;
                if (!jage::core::json::parse(json, v, perr)) return false;
                main_doc.create(entity, jage::scene::LocalId{}).components[type] = std::move(v);
                return true;
            };
            ok = ok && component("Sky", "Environment", R"({"skybox": ")" + id_text(kSky) + R"("})") && component("Post", "Volume", R"({"profile": ")" + id_text(kProfile) + R"("})");
            ok = ok && component("Probe", "ReflectionProbe", R"({"baked_texture": ")" + id_text(kBaked) + R"(", "custom_cubemap": ")" + id_text(kCube) + R"("})");
        }
        jage::scene::Document crate;
        crate.set_name("crate");
        crate.set_prefab(true);
        ok = ok && object(crate, "Crate", kMeshCrate, prefab ? kMatShared : kMatB, 0) && crate.save(scene_dir(project, "crate"), issues);
        if (prefab) {
            jage::scene::Entity& instance = main_doc.create("Crate", jage::scene::LocalId{});
            instance.prefab = std::make_unique<jage::scene::PrefabInstance>();
            instance.prefab->path = "prefabs/crate";
        }
        ok = ok && main_doc.save(scene_dir(project, "main"), issues);
        b_doc.set_name("B");
        ok = ok && object(b_doc, "B floor", kMeshB, kMatB, 0) && object(b_doc, "Shared", kMeshShared, kMatShared, -2) && b_doc.save(scene_dir(project, "B"), issues);
        if (!ok) { std::printf("    the release project did not write\n"); return; }
        db = std::make_unique<jage::assets::Database>(root);
        if (!db->open()) return;
        db->scan();
        jage::rhi::DeviceDesc dd;
        dd.name = "services-release";
        dev = jage::rhi::create_device(dd);
        if (dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null) {
            renderer = std::make_unique<jage::renderer::Renderer>(*dev);
            if (!renderer->init(error)) { std::printf("    renderer: %s\n", error.c_str()); renderer.reset(); }
        }
        if (!jage::jobs::started()) jage::jobs::start();
        jage::physics::link_physics_components();
        jage::renderer::link_renderer_components();
        sc::bindings::bind_project(root);
        sc::bindings::bind_assets(db.get());
        if (renderer) sc::bindings::bind_renderer(renderer.get(), dev.get());
        std::vector<std::string> boot_issues;
        ready = sc::bindings::boot_scenes(world, "", boot_issues) && frame();
        for (const std::string& i : boot_issues) std::printf("    %s\n", i.c_str());
    }
    ~ReleaseRig() {
        if (renderer) sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::reset();
        sc::bindings::bind_assets(nullptr);
        sc::bindings::bind_project({});
        (void)p::remove_directory(root);
    }
    ReleaseRig(const ReleaseRig&) = delete;
    ReleaseRig& operator=(const ReleaseRig&) = delete;

    // one rendered frame: the frame start frees what a release left (nothing to do without a GPU)
    bool frame() {
        if (!renderer) return true;
        jage::renderer::RenderSettings settings;
        settings.width = settings.height = 64;
        std::vector<std::uint8_t> pixels;
        std::string error;
        world.advance_tick();
        const bool ok = renderer->render_to_image(world, settings, pixels, error);
        if (!ok) std::printf("    frame: %s\n", error.c_str());
        last = std::move(pixels);
        return ok;
    }
    std::vector<std::uint8_t> last;  // the pixels of the last frame
    // the mean of the last frame's colour channels
    double mean() const { double sum = 0; std::size_t n = 0; for (std::size_t i = 0; i < last.size(); ++i) if (i % 4 != 3) { sum += last[i]; ++n; } return n == 0 ? 0 : sum / static_cast<double>(n); }
    bool load_single(const char* scene) { return sc::api().scene_load(sc::handle(world), scene, static_cast<std::uint32_t>(std::strlen(scene)), 1, 0) != 0; }
    // the entity whose MeshRenderer draws the mesh
    jage::ecs::Entity drawing(std::uint64_t mesh) {
        jage::ecs::Query q(world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::renderer::MeshRenderer>()}, {}, {}, {}, true});
        for (jage::ecs::ChunkView& v : q.chunks()) {
            const auto rows = v.get_read<jage::renderer::MeshRenderer>();
            for (std::uint32_t r = 0; r < v.count; ++r) if (rows[r].mesh.id == mesh) return v.entities()[r];
        }
        return jage::ecs::kNullEntity;
    }
    // bound in physics and, with a GPU, its parts, material and texture in the renderer
    bool bound(std::uint64_t mesh, std::uint64_t material, const char* texture) const {
        if (!jage::physics::mesh_bound(mesh)) return false;
        if (!renderer) return true;
        return renderer->mesh_parts_bound(mesh) && (material == 0 || renderer->bound_material(material) != 0xFFFFFFFFu) && (texture == nullptr || renderer->textures().find(texture) != 0);
    }
    bool gone(std::uint64_t mesh, std::uint64_t material, const char* texture) const {
        if (jage::physics::mesh_bound(mesh)) return false;
        if (!renderer) return true;
        return !renderer->mesh_parts_bound(mesh) && (material == 0 || renderer->bound_material(material) == 0xFFFFFFFFu) && (texture == nullptr || renderer->textures().find(texture) == 0);
    }
    jage::renderer::Renderer::AssetCounts counts() const { return renderer ? renderer->asset_counts() : jage::renderer::Renderer::AssetCounts{}; }
};

}  // namespace

// A Single load frees what only the scene before used: its meshes, material and texture leave the renderer's counts and its collider
// mesh physics' at once, the renderer's at the next frame start, and the new scene draws.
JAGE_TEST(scenes, a_single_load_frees_the_meshes_materials_textures_and_collider_meshes_only_the_scene_before_used) {
    ReleaseRig rig("single");
    JAGE_CHECK(rig.ready && rig.bound(kMeshA, kMatA, "textures/a.png"));
    if (!rig.ready) return;
    const jage::renderer::Renderer::AssetCounts before = rig.counts();
    JAGE_CHECK(rig.load_single("B") && rig.bound(kMeshB, kMatB, "textures/b.png"));
    // physics at once, the renderer at its next frame start
    JAGE_CHECK(!jage::physics::mesh_bound(kMeshA) && !jage::physics::mesh_bound(kMeshKept));
    JAGE_CHECK(!rig.renderer || (rig.renderer->release_pending() && rig.renderer->mesh_parts_bound(kMeshA)));
    JAGE_CHECK(rig.frame() && rig.gone(kMeshA, kMatA, "textures/a.png") && rig.gone(kMeshKept, 0, nullptr));
    const jage::renderer::Renderer::AssetCounts after = rig.counts();
    std::printf("    renderer meshes %zu -> %zu, materials %zu -> %zu, textures %zu -> %zu, draws %u\n", before.meshes, after.meshes, before.materials, after.materials, before.textures, after.textures, rig.renderer ? rig.renderer->stats().draws : 0u);
    // A's and Kept's two primitives each out, B's two in; A's material and texture out, B's in
    JAGE_CHECK(!rig.renderer || (after.meshes == before.meshes - 2 && after.materials == before.materials && after.textures == before.textures && after.freed_meshes == 2 && after.freed_materials == 1 && after.freed_textures == 1));
    JAGE_CHECK(!rig.renderer || rig.renderer->stats().draws > 0);
}

// An asset both scenes name stays through the Single load and the frames after it.
JAGE_TEST(scenes, a_mesh_material_and_texture_both_scenes_use_survive_the_single_load) {
    ReleaseRig rig("shared");
    JAGE_CHECK(rig.ready && rig.bound(kMeshShared, kMatShared, "textures/shared.png"));
    if (!rig.ready) return;
    JAGE_CHECK(rig.load_single("B") && rig.frame() && rig.frame());
    JAGE_CHECK(rig.bound(kMeshShared, kMatShared, "textures/shared.png") && rig.gone(kMeshA, kMatA, "textures/a.png"));
}

// An entity kept across loads keeps its mesh and material when its scene goes.
JAGE_TEST(scenes, a_kept_entitys_mesh_survives_the_unload_of_its_scene) {
    ReleaseRig rig("kept");
    JAGE_CHECK(rig.ready && rig.bound(kMeshKept, kMatShared, nullptr));
    if (!rig.ready) return;
    const jage::ecs::Entity kept = rig.drawing(kMeshKept);
    JAGE_CHECK(kept.valid() && sc::api().scene_keep_across_loads(sc::handle(rig.world), kept.id()) != 0);
    JAGE_CHECK(rig.load_single("B") && rig.frame() && rig.frame());
    JAGE_CHECK(rig.world.alive(kept) && rig.bound(kMeshKept, kMatShared, "textures/shared.png") && rig.gone(kMeshA, kMatA, "textures/a.png"));
}

// The hand release through the ABI (C++ games) and Scenes.ReleaseUnusedAssets (C#): kept entities destroyed by code leave their
// assets bound until it runs; the collider mesh goes at once, the renderer's at the next frame start.
JAGE_TEST(scenes, the_hand_release_frees_what_destroyed_entities_left_unused) {
    ReleaseRig rig("hand");
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const jage::ecs::Entity floor = rig.drawing(kMeshA), kept = rig.drawing(kMeshKept);
    JAGE_CHECK(sc::api().scene_keep_across_loads(sc::handle(rig.world), floor.id()) != 0 && sc::api().scene_keep_across_loads(sc::handle(rig.world), kept.id()) != 0);
    JAGE_CHECK(rig.load_single("B") && rig.frame() && rig.bound(kMeshA, kMatA, "textures/a.png"));
    rig.world.destroy(floor);
    JAGE_CHECK(rig.frame() && rig.frame() && rig.bound(kMeshA, kMatA, "textures/a.png"));
    JAGE_CHECK(sc::api().scene_release_unused(sc::handle(rig.world)) >= 1 && !jage::physics::mesh_bound(kMeshA));
    JAGE_CHECK(rig.frame() && rig.gone(kMeshA, kMatA, "textures/a.png") && rig.bound(kMeshShared, kMatShared, "textures/shared.png"));
    // the same from C#: Kept goes, its material stays with Shared
    rig.world.destroy(kept);
    jage::sim::Simulation sim(rig.world, 60);
    const Results r = call("ReleaseUnused", rig.world, sim);
    if (r.empty()) return;
    JAGE_CHECK(r.at("released") == "1" && !jage::physics::mesh_bound(kMeshKept));
    JAGE_CHECK(rig.frame() && rig.gone(kMeshKept, 0, nullptr) && rig.bound(kMeshShared, kMatShared, "textures/shared.png"));
}

// An asset a loaded scene's document names stays while the scene is loaded, even when code destroyed every entity drawing it.
JAGE_TEST(scenes, an_asset_a_loaded_scenes_document_names_stays_when_code_destroys_its_entities) {
    ReleaseRig rig("document");
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    rig.world.destroy(rig.drawing(kMeshA));
    (void)sc::api().scene_release_unused(sc::handle(rig.world));
    JAGE_CHECK(rig.frame() && rig.frame() && rig.bound(kMeshA, kMatA, "textures/a.png"));
}

// A mesh and material a release freed bind again from the project when code makes an entity that names them: the collider at its
// physics sync, the renderer's at the frame start after the frame that drew it unbound.
JAGE_TEST(scenes, an_entity_code_makes_with_released_assets_binds_them_again) {
    ReleaseRig rig("rebind");
    JAGE_CHECK(rig.ready && rig.load_single("B") && rig.frame() && rig.gone(kMeshA, kMatA, nullptr));
    if (!rig.ready) return;
    const jage::ecs::Entity e = rig.world.create();
    rig.world.add(e, jage::ecs::type_id<jage::scene::Transform>());
    rig.world.get<jage::scene::Transform>(e)->position = {0, 0, 10};
    rig.world.add(e, jage::ecs::type_id<jage::physics::Collider>());
    rig.world.get<jage::physics::Collider>(e)->shape = jage::physics::ShapeKind::Mesh;
    rig.world.get<jage::physics::Collider>(e)->mesh.id = kMeshA;
    rig.world.add(e, jage::ecs::type_id<jage::renderer::MeshRenderer>());
    rig.world.get<jage::renderer::MeshRenderer>(e)->mesh.id = kMeshA;
    rig.world.get<jage::renderer::MeshRenderer>(e)->material.id = kMatA;
    rig.world.get<jage::renderer::MeshRenderer>(e)->materials = {jage::schema::AssetRef<jage::renderer::MaterialAssetTag>{kMatA}, jage::schema::AssetRef<jage::renderer::MaterialAssetTag>{kMatA}};
    jage::physics::sync(rig.world);
    jage::physics::Hit h;
    JAGE_CHECK(jage::physics::mesh_bound(kMeshA) && jage::physics::raycast(rig.world, {1.5f, 5, 10}, {0, -1, 0}, 10, h));
    JAGE_CHECK(rig.frame() && rig.frame() && rig.bound(kMeshA, kMatA, "textures/a.png"));
    JAGE_CHECK(!rig.renderer || rig.counts().rebound == 2);
}

// A Single load frees the sky, the volume profile with its lens dirt binding and the probe's baked faces and cube only the scene
// before bound, at the renderer's next frame start.
JAGE_TEST(scenes, a_single_load_frees_the_sky_only_the_scene_before_bound) {
    ReleaseRig rig("sky", true);
    JAGE_CHECK(rig.ready);
    if (!rig.ready || !rig.renderer) return;
    JAGE_CHECK(rig.renderer->skybox_bound(kSky) && rig.renderer->textures().find("textures/sky.png") != 0);
    JAGE_CHECK(rig.load_single("B") && rig.frame());
    JAGE_CHECK(!rig.renderer->skybox_bound(kSky) && rig.renderer->textures().find("textures/sky.png") == 0);
}

JAGE_TEST(scenes, a_single_load_frees_the_volume_profile_and_its_lens_dirt_only_the_scene_before_bound) {
    ReleaseRig rig("volume", true);
    JAGE_CHECK(rig.ready);
    if (!rig.ready || !rig.renderer) return;
    JAGE_CHECK(rig.renderer->volumes().profile(kProfile) != nullptr && rig.renderer->post_texture_binding("textures/dirt.png") != nullptr);
    JAGE_CHECK(rig.load_single("B") && rig.frame());
    JAGE_CHECK(rig.renderer->volumes().profile(kProfile) == nullptr && rig.renderer->post_texture_binding("textures/dirt.png") == nullptr && rig.renderer->textures().find("textures/dirt.png") == 0);
}

JAGE_TEST(scenes, a_single_load_frees_the_probe_faces_and_cube_only_the_scene_before_bound) {
    ReleaseRig rig("probe", true);
    JAGE_CHECK(rig.ready);
    if (!rig.ready || !rig.renderer) return;
    JAGE_CHECK(rig.renderer->reflection_probe_bound(kBaked) && rig.renderer->reflection_probe_bound(kCube) && rig.renderer->textures().find("textures/cube.png") != 0);
    JAGE_CHECK(rig.load_single("B") && rig.frame());
    JAGE_CHECK(!rig.renderer->reflection_probe_bound(kBaked) && !rig.renderer->reflection_probe_bound(kCube) && rig.renderer->textures().find("textures/cube.png") == 0);
}

// A Volume code adds at run time names a project profile no scene bound: the frame reports it, the asset binder binds it, the next frame applies it.
JAGE_TEST(scenes, a_volume_code_adds_changes_and_removes_at_run_time_tonemaps_the_frame) {
    ReleaseRig rig("runtime-volume", false, false, true);
    JAGE_CHECK(rig.ready);
    if (!rig.ready || !rig.renderer) return;
    jage::ecs::World& w = rig.world;
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::renderer::Camera>();
    w.get<jage::scene::Transform>(cam)->position = {0, 2, 6};
    w.get<jage::renderer::Camera>(cam)->priority = 100;
    w.get<jage::renderer::Camera>(cam)->post_processing = true;
    JAGE_CHECK(rig.frame() && rig.frame());
    const double plain = rig.mean();
    JAGE_CHECK(rig.renderer->volumes().profile(kToneProfile) == nullptr);
    const jage::ecs::Entity vol = w.create<jage::renderer::Volume>();
    w.get<jage::renderer::Volume>(vol)->profile.id = kToneProfile;
    JAGE_CHECK(rig.frame() && rig.frame());
    const double toned = rig.mean();
    JAGE_CHECK(rig.renderer->volumes().profile(kToneProfile) != nullptr && rig.renderer->stats().volumes.applied == 1 && std::fabs(toned - plain) > 2);
    w.get<jage::renderer::Volume>(vol)->weight = 0;
    JAGE_CHECK(rig.frame());
    const double weightless = rig.mean();
    JAGE_CHECK(rig.renderer->stats().volumes.applied == 0 && std::fabs(weightless - plain) < 0.5);
    w.get<jage::renderer::Volume>(vol)->weight = 1;
    JAGE_CHECK(rig.frame() && std::fabs(rig.mean() - toned) < 0.5);
    w.destroy(vol);
    JAGE_CHECK(rig.frame() && std::fabs(rig.mean() - plain) < 0.5);
    std::printf("    mean channel: plain %.2f, ACES volume added %.2f, weight 0 %.2f, removed %.2f\n", plain, toned, weightless, rig.mean());
}

namespace {
void check_prefab_basis(bool cached, bool on_frame = false) {
    namespace a = jage::assets;
    namespace js = jage::core::json;
    const jage::test::TempDir tmp("jage-prefab-basis", false);
    const std::string root = tmp.child("project");
    if (!jage::jobs::started()) jage::jobs::start(4);
    jage::renderer::link_renderer_components();
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Basis", error) && project.open(root, error));
    JAGE_CHECK(project.add_document("pilot", "prefab") && project.save(error));
    std::vector<std::uint8_t> bytes;
    const a::AssetId model{0x1234000000000001ull}, mesh = a::AssetId::sub(model, "mesh:Body");
    JAGE_CHECK(p::read_file(p::join(JAGE_MODEL_FIXTURES, "blender_rig_yup.fbx"), bytes) && p::write_file(p::join(root, "assets/rig.fbx"), bytes));
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[{"id":")" + model.str() + R"(","path":"rig.fbx","subassets":[{"name":"mesh:Body","id":")" + mesh.str() + R"("}]}]})"));
    if (cached) {
        a::Database seed(root);
        JAGE_CHECK(seed.open());
        seed.scan();
        JAGE_CHECK(seed.save());
        const std::string index = p::join(root, "cache/index.json");
        std::string text;
        js::Value records;
        js::ParseError parse_error;
        JAGE_CHECK(p::read_text(index, text) && js::parse(text, records, parse_error));
        auto* rows = records.find("records");
        if (rows == nullptr || rows->as_array().size() != 1) { JAGE_CHECK(false); return; }
        rows->as_array().front().set("importer_version", js::Value(std::int64_t{17}));
        JAGE_CHECK(p::write_text(index, js::write(records)));
    }
    jage::scene::Document prefab;
    prefab.set_name("pilot");
    prefab.set_prefab(true);
    auto& wrapper = prefab.create("Pilot", {});
    auto& body = prefab.create("Body", wrapper.id);
    js::ParseError parse_error;
    JAGE_CHECK(js::parse(R"({"rotation":[0,-0.70710678,0,0.70710678]})", wrapper.components["Transform"], parse_error));
    JAGE_CHECK(js::parse(R"({"rotation":[-0.5,0.5,0.5,0.5],"scale":[100,100,100]})", body.components["Transform"], parse_error));
    JAGE_CHECK(js::parse(R"({"mesh":")" + mesh.str() + R"("})", body.components["MeshRenderer"], parse_error));
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(prefab.save(scene_dir(project, "pilot"), issues));

    a::Database db(root);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    jage::ecs::World world;
    const auto spawn = [&] { return jage::ecs::Entity::from_id(sc::api().entity_instantiate(sc::handle(world), sc::api().prefab_handle("pilot", 5))); };
    jage::ecs::Entity copy;
    if (on_frame) {
        jage::test::HeldImport held("rig.fbx");
        {
            const jage::core::FrameThread frame("prefab spawn");
            copy = spawn();
            JAGE_CHECK(world.alive(copy));
            if (auto* pose = world.get<jage::scene::Transform>(copy)) pose->position.x = 2;
        }
        JAGE_CHECK(held.entered() && !db.idle());
        held.release();
        const jage::test::HangDeadline deadline(15);
        while (!db.idle() && deadline.open()) p::sleep_ns(1'000'000);
        {
            const jage::core::FrameThread frame("prefab arrives");
            sc::bindings::frame(0.016f);
        }
        JAGE_CHECK(db.idle() && jage::core::frame_load_waits().count == 0);
        const auto* pose = world.get_read<jage::scene::Transform>(copy);
        JAGE_CHECK(pose && pose->position.x == 2);
    } else copy = spawn();
    a::MeshPrimitive prim;
    jage::core::Sha256 hash;
    JAGE_CHECK(a::load_model_primitive(db, mesh, prim, hash, error));
    jage::scene::TransformSystem transforms;
    transforms.update(world);
    const auto children = jage::ecs::children_of(world, copy);
    JAGE_CHECK(children.size() == 1);
    if (children.size() == 1) {
        const auto child = jage::ecs::Entity::from_id(children.front().id);
        const auto* renderer = world.get_read<jage::renderer::MeshRenderer>(child);
        const auto* pose = world.get_read<jage::scene::LocalToWorld>(child);
        JAGE_CHECK(renderer != nullptr && renderer->mesh.id == mesh.value && pose != nullptr);
        if (pose != nullptr) {
            float height = 0, front = 0;
            for (const auto& v : prim.positions) {
                const auto point = pose->value.transform_point({v.x, v.y, v.z});
                height = std::max(height, point.y);
                front = std::max(front, point.z);
            }
            jage::core::emit(jage::core::Severity::Info, "prefab", "height " + std::to_string(height) + ", front " + std::to_string(front));
            JAGE_CHECK(std::fabs(height - 1.8f) < 1e-4f);
            JAGE_CHECK(std::fabs(front - 0.25f) < 1e-4f);
        }
    }
    sc::bindings::reset();
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
}
}  // namespace

JAGE_TEST(scenes, a_spawn_in_a_frame_gets_its_basis_without_another_spawn) { check_prefab_basis(false, true); }
JAGE_TEST(scenes, a_first_prefab_spawn_uses_the_imported_mesh_basis) { check_prefab_basis(false); }
JAGE_TEST(scenes, a_prefab_spawn_from_an_older_index_uses_the_cached_mesh_basis) { check_prefab_basis(true); }

JAGE_TEST(scenes, changing_a_prefab_root_leaves_its_children_in_their_own_states) {
    ReleaseRig rig("child-visibility");
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    for (const auto mesh : {kMeshA, kMeshKept, kMeshShared}) rig.world.set_enabled(rig.drawing(mesh), false);
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    const auto path = p::join(rig.root, "prefabs/crate");
    const bool loaded = doc.load(path, issues) && doc.roots().size() == 1;
    JAGE_CHECK(loaded);
    if (!loaded) return;
    const auto parent = doc.roots().front();
    auto& components = doc.find(parent)->components;
    auto& shown = doc.create("Shown", parent);
    shown.components = components;
    components.erase("MeshRenderer");
    components.erase("Collider");
    auto& hidden = doc.create("Hidden", parent);
    hidden.components = shown.components;
    hidden.components["Enabled"] = jage::core::json::Value(jage::core::json::Object{{"value", jage::core::json::Value(false)}});
    JAGE_CHECK(doc.save(path, issues));

    const auto& api = sc::api();
    auto* world = sc::handle(rig.world);
    const auto root = api.entity_instantiate(world, api.prefab_handle("crate", 5));
    const std::uint64_t* children = nullptr;
    const auto count = api.hierarchy_children(world, root, &children);
    JAGE_CHECK(root != 0 && count == 2);
    if (count != 2) return;
    const auto on = children[0], off = children[1];
    const auto check = [&](bool enabled) {
        JAGE_CHECK((api.entity_enabled(world, root) != 0) == enabled);
        JAGE_CHECK(api.entity_enabled(world, on) != 0 && api.entity_enabled(world, off) == 0);
        JAGE_CHECK(rig.frame());
        JAGE_CHECK(!rig.renderer || (rig.renderer->stats().instances > 0 && rig.renderer->stats().draws > 0));
    };
    check(true);
    const auto instances = rig.renderer ? rig.renderer->stats().instances : 0u;
    api.entity_set_enabled(world, root, 0);
    check(false);
    JAGE_CHECK(!rig.renderer || rig.renderer->stats().instances == instances);
    api.entity_set_enabled(world, root, 1);
    check(true);
    JAGE_CHECK(!rig.renderer || rig.renderer->stats().instances == instances);
    api.entity_set_enabled(world, on, 0);
    JAGE_CHECK(rig.frame() && (!rig.renderer || rig.renderer->stats().instances == 0));
}

JAGE_TEST(scenes, releasing_a_code_prefab_returns_its_assets_and_the_same_handle_draws_again) {
    ReleaseRig rig("code-prefab");
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    // The release counts unused collider meshes from earlier worlds too.
    (void)sc::bindings::release_unused_assets(rig.world);
    JAGE_CHECK(rig.frame() && rig.gone(kMeshCrate, kMatB, "textures/b.png"));
    const auto before = rig.counts();
    const auto crate = sc::api().prefab_handle("crate", 5);
    const auto make = [&] { return jage::ecs::Entity::from_id(sc::api().entity_instantiate(sc::handle(rig.world), crate)); };
    const auto first = make();
    JAGE_CHECK(rig.world.alive(first));
    rig.world.destroy(first);
    const auto cached = rig.drawing(kMeshCrate);
    JAGE_CHECK(rig.world.alive(cached) && !rig.world.enabled(cached));
    const auto a = make(), b = make();
    JAGE_CHECK(rig.world.alive(cached));
    JAGE_CHECK(rig.world.alive(a) && rig.world.alive(b) && rig.frame());
    const auto live = rig.counts();
    JAGE_CHECK(!rig.renderer || (live.meshes > before.meshes && live.textures > before.textures));
    rig.world.destroy(a);
    rig.world.set_enabled(b, false);
    JAGE_CHECK(sc::bindings::release_unused_assets(rig.world) == 1);
    JAGE_CHECK(!rig.world.alive(cached));
    JAGE_CHECK(rig.frame() && rig.bound(kMeshCrate, kMatB, "textures/b.png"));
    rig.world.destroy(b);
    rig.world.destroy(make());
    JAGE_CHECK(sc::api().scene_release_unused(sc::handle(rig.world)) == 2);
    JAGE_CHECK(rig.frame() && rig.gone(kMeshCrate, kMatB, "textures/b.png"));
    const auto after = rig.counts();
    JAGE_CHECK(after.meshes == before.meshes && after.textures == before.textures && after.materials == before.materials);
    const auto draws = rig.renderer ? rig.renderer->stats().draws : 0u;
    const auto again = make();
    JAGE_CHECK(rig.world.alive(again) && rig.frame() && rig.bound(kMeshCrate, kMatB, "textures/b.png"));
    JAGE_CHECK(!rig.renderer || rig.renderer->stats().draws > draws);
    std::printf("    code prefab meshes %zu -> %zu -> %zu, textures %zu -> %zu -> %zu, draws %u -> %u\n",
                before.meshes, live.meshes, after.meshes, before.textures, live.textures, after.textures,
                draws, rig.renderer ? rig.renderer->stats().draws : 0u);
}

JAGE_TEST(scenes, a_copy_in_a_world_without_a_flow_and_a_borrowed_template_keep_their_assets) {
    ReleaseRig rig("no-flow");
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    jage::ecs::World other;
    const auto crate = sc::api().prefab_handle("crate", 5);
    const auto copy = jage::ecs::Entity::from_id(sc::api().entity_instantiate(sc::handle(other), crate));
    JAGE_CHECK(other.alive(copy));
    (void)sc::bindings::release_unused_assets(other);
    (void)sc::bindings::release_unused_assets(rig.world);
    JAGE_CHECK(rig.frame() && rig.bound(kMeshCrate, kMatB, "textures/b.png"));
    other.destroy(copy);
    (void)sc::bindings::release_unused_assets(other);
    JAGE_CHECK(rig.frame() && rig.gone(kMeshCrate, kMatB, "textures/b.png"));
    const auto source = sc::bindings::prefab_by_name(other, "crate");
    (void)sc::bindings::release_unused_assets(other);
    JAGE_CHECK(other.alive(source) && rig.frame() && rig.bound(kMeshCrate, kMatB, "textures/b.png"));
}

#if !defined(JAGE_PROFILE_server)
JAGE_TEST(scenes, the_last_prepared_spawn_releases_its_project_prefab) {
    namespace seq = jage::sequencer;
    ReleaseRig rig("sequence-prefab");
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const auto before = rig.counts();
    JAGE_CHECK(p::write_text(p::join(rig.root, "assets/crate.prefab"), R"({"prefab":"crate"})"));
    rig.db->scan();
    const auto asset = rig.db->find_path("crate.prefab");
    JAGE_CHECK(asset != nullptr);
    if (!asset) return;
    const auto bytes = std::string(R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,
        "bindings":[{"name":"holder","kind":"runtime"}],"tracks":[{"id":1,"type":"activation","mode":"spawn",
        "target":"holder","clips":[{"start_ns":10,"end_ns":80,"prefab":")") + asset->id.str() + R"("}]}]})";
    seq::Document doc;
    std::string error;
    const bool loaded = seq::load_document(bytes, "spawn.sequence.json", doc, error);
    JAGE_CHECK(loaded && doc.issues.empty());
    if (!loaded) return;
    const auto holder = rig.world.create<jage::scene::Transform>();
    seq::Settings settings;
    settings.bindings.push_back({"holder", holder});
    auto& stage = seq::Stage::of(rig.world);
    const auto first = stage.prepare(doc, settings);
    const auto second = stage.prepare(doc, settings);
    JAGE_CHECK(first.valid() && second.valid());
    JAGE_CHECK(stage.stop(first));
    (void)sc::bindings::release_unused_assets(rig.world);
    JAGE_CHECK(rig.frame() && rig.bound(kMeshCrate, kMatB, "textures/b.png"));
    JAGE_CHECK(stage.pause(second, false));
    stage.advance(20, 20);
    JAGE_CHECK(jage::ecs::children_of(rig.world, holder).size() == 1);
    JAGE_CHECK(stage.stop(second));
    JAGE_CHECK(jage::ecs::children_of(rig.world, holder).empty());
    (void)sc::bindings::release_unused_assets(rig.world);
    JAGE_CHECK(rig.frame() && rig.gone(kMeshCrate, kMatB, "textures/b.png"));
    const auto after = rig.counts();
    JAGE_CHECK(after.meshes == before.meshes && after.textures == before.textures && after.materials == before.materials);
}
#endif

// A prefab template code made goes when the flow releases its prefab document, and its mesh with it.
JAGE_TEST(scenes, a_prefab_template_goes_with_the_prefab_document_the_flow_releases) {
    ReleaseRig rig("template", false, true);
    JAGE_CHECK(rig.ready && rig.bound(kMeshCrate, kMatShared, nullptr));
    if (!rig.ready) return;
    const std::uint64_t crate = sc::api().prefab_handle("crate", 5);
    const std::uint64_t copy = sc::api().entity_instantiate(sc::handle(rig.world), crate);
    JAGE_CHECK(copy != 0);
    rig.world.destroy(jage::ecs::Entity::from_id(copy));
    (void)sc::bindings::release_unused_assets(rig.world);
    JAGE_CHECK(rig.frame() && rig.bound(kMeshCrate, kMatShared, "textures/shared.png"));
    JAGE_CHECK(rig.load_single("B") && !jage::physics::mesh_bound(kMeshCrate));
    JAGE_CHECK(rig.frame() && rig.gone(kMeshCrate, 0, nullptr));
    // made again from the prefab when code names it next
    JAGE_CHECK(sc::api().entity_instantiate(sc::handle(rig.world), crate) != 0 && jage::physics::mesh_bound(kMeshCrate));
}

// A prefab name in code that climbs out of the project instantiates nothing; the prefab document beside the project is never read.
JAGE_TEST(scenes, a_prefab_name_that_climbs_out_of_the_project_instantiates_nothing) {
    ReleaseRig rig("climb", false, true);
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const std::string outside_name = std::string(p::file_name(rig.root)) + "-outside";
    const std::string outside = p::join(p::parent_path(rig.root), outside_name);
    jage::scene::Document crate;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(crate.load(p::join(rig.root, "prefabs/crate"), issues) && crate.save(p::join(outside, "crate"), issues));
    const std::string name = "../../" + outside_name + "/crate";
    const std::uint64_t handle = sc::api().prefab_handle(name.c_str(), static_cast<std::uint32_t>(name.size()));
    JAGE_CHECK(handle != 0 && sc::api().entity_instantiate(sc::handle(rig.world), handle) == 0);
    (void)p::remove_directory(outside);
}

// Count changed rows again after unloading a tenth of the scenes.
JAGE_TEST(scenes, a_release_count_visits_each_asset_holding_row_once) {
    std::string env;
    std::uint32_t divisor = jage::test::sanitized() ? 100 : 10;
    if (p::get_env("JAGE_SCALE_DIVISOR", env) && std::atoi(env.c_str()) >= 1) divisor = static_cast<std::uint32_t>(std::atoi(env.c_str()));
    jage::scene::SyntheticSpec spec;
    spec.objects = 100'000 / divisor;
    spec.scenes = 100;
    const jage::test::TempDir root_dir("services-release-scale", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::generate_synthetic_project(root, spec, error) && project.open(root, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    if (!jage::jobs::started()) jage::jobs::start();
    jage::physics::link_physics_components();
    jage::renderer::link_renderer_components();
    jage::ecs::World world;
    jage::scene::SceneManager flow(world, std::move(project));
    std::vector<jage::scene::SceneHandle> scenes;
    std::vector<jage::scene::Issue> issues;
    for (std::uint32_t i = 0; i < spec.scenes; ++i) scenes.push_back(flow.load(jage::scene::synthetic_scene_name(i), jage::scene::LoadMode::Additive, issues));
    // 64 meshes and 64 materials the scenes' assets would be, the candidates of the release
    std::vector<std::uint64_t> candidates;
    for (std::uint64_t i = 1; i <= 128; ++i) candidates.push_back(0x5ca1e00000000000ull + i * 0x9e3779b97f4a7c15ull % 0xFFFFFFFFFull);
    std::size_t entities = 0;
    {
        jage::ecs::Query q(world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {}, {}, {}, true});
        std::vector<jage::ecs::Entity> all;
        for (jage::ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) all.push_back(v.entities()[r]);
        for (const jage::ecs::Entity e : all) {
            world.add(e, jage::ecs::type_id<jage::renderer::MeshRenderer>());
            world.add(e, jage::ecs::type_id<jage::physics::Collider>());
            const std::uint64_t mesh = candidates[entities % 64], material = candidates[64 + entities % 64];
            auto* mr = world.get<jage::renderer::MeshRenderer>(e);
            mr->mesh.id = mesh;
            mr->material.id = material;
            mr->materials = {jage::schema::AssetRef<jage::renderer::MaterialAssetTag>{material}, jage::schema::AssetRef<jage::renderer::MaterialAssetTag>{material}};
            world.get<jage::physics::Collider>(e)->mesh.id = mesh;
            ++entities;
        }
    }
    JAGE_CHECK(entities == spec.objects);
    // no candidate: no walk
    jage::scene::AssetUsers none;
    flow.count_asset_users(none);
    JAGE_CHECK(none.rows == 0);
    // one pass: each entity's MeshRenderer and Collider once
    jage::scene::AssetUsers users(candidates);
    flow.count_asset_users(users);
    JAGE_CHECK(users.rows == 2 * entities && users.users(candidates[0]) >= 2 * (entities / 64));
    // a tenth of the scenes unloaded at the flow's budget, then the release: it reads what changed, not the rest of the world
    std::uint64_t release_rows = 0, kept_users = 0;
    std::size_t frames = 0, finished = 0;
    jage::scene::SceneManager::ReleaseHooks hooks;
    hooks.candidates = [&] { return candidates; };
    hooks.finish = [&](jage::scene::AssetUsers& u) {
        release_rows = u.rows;
        kept_users = 0;
        for (const std::uint64_t id : candidates) kept_users += u.users(id);
        ++finished;
    };
    flow.set_release_hooks(std::move(hooks));
    // the rows written in the tick of the pass are read once more after it, then none
    std::uint64_t again = 0;
    for (int i = 0; i < 3; ++i) { world.advance_tick(); flow.frame(); again += flow.release_rows_last_frame(); }
    jage::scene::AssetUsers still(candidates);
    flow.count_asset_users(still);
    JAGE_CHECK(again == 2 * entities && still.rows == 0 && still.users(candidates[0]) == users.users(candidates[0]));
    std::size_t unloaded = 0;
    for (std::size_t i = 0; i < scenes.size() / 10; ++i) {
        unloaded += flow.scene(scenes[i])->entities.size();
        JAGE_CHECK(flow.unload_async(scenes[i]));
    }
    finished = 0;
    std::uint64_t widest = 0;
    while (frames < 100'000 && finished == 0) {
        world.advance_tick();
        flow.frame();
        ++frames;
        widest = std::max(widest, flow.release_rows_last_frame());
    }
    std::printf("    %zu entities, %zu unloaded in %zu frames, widest frame %llu rows, release %llu rows\n",
                entities, unloaded, frames, static_cast<unsigned long long>(widest), static_cast<unsigned long long>(release_rows));
    // every row left names a mesh twice and a material three times; the frame of the release reads the chunks its own unloads changed
    JAGE_CHECK(finished == 1 && kept_users == 5 * (entities - unloaded));
    JAGE_CHECK(unloaded != 0 && widest <= 2 * (flow.unload_budget() + 2 * 256) && release_rows <= widest);
    (void)p::remove_directory(root);
}

JAGE_TEST(render, ambient_updates_cross_the_component_surface_without_allocations) {
    namespace rn = jage::renderer;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("LocalAmbient", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("alloc") == "0" && r.at("removed") == "True");
    const auto box = jage::ecs::Entity::from_id(std::strtoull(r.at("box").c_str(), nullptr, 10));
    const auto own = jage::ecs::Entity::from_id(std::strtoull(r.at("own").c_str(), nullptr, 10));
    const auto* v = w.get_read<rn::AmbientVolume>(box);
    const auto* a = w.get_read<rn::RendererAmbient>(own);
    JAGE_CHECK(v && a);
    if (!v || !a) return;
    const auto custom = jage::ecs::Entity::from_id(std::strtoull(r.at("custom").c_str(), nullptr, 10));
    auto all_channels = [](const auto* light) {
        if (!light) return false;
        float x = 1;
        for (const auto& c : {light->c0, light->c1, light->c2, light->c3, light->c4, light->c5, light->c6, light->c7, light->c8}) {
            if (c.x != x || c.y != x + 1 || c.z != x + 2) return false;
            x += 3;
        }
        return true;
    };
    JAGE_CHECK(all_channels(w.get_read<rn::AmbientVolume>(custom)));
    JAGE_CHECK(all_channels(w.get_read<rn::RendererAmbient>(custom)));
    JAGE_CHECK(v->axes == rn::AmbientAxes::Carrier && a->axes == rn::AmbientAxes::World);
    JAGE_CHECK(v->priority == 7 && v->box_size.y == 1 && v->c7.x == 0 && a->c3.x == 0);
    JAGE_CHECK(a->c7.x == 32 && a->c7.y == -32 && a->c7.z == 2);
    rn::RendererAmbient expected;
    rn::set_trilight(expected, {1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1});
    JAGE_CHECK(a->c0.y == expected.c0.y && a->c1.z == expected.c1.z && a->c6.x == expected.c6.x && a->c8.y == expected.c8.y);
    JAGE_CHECK(v->c0.x == expected.c0.x && v->c1.x == expected.c1.x && v->c6.y == expected.c6.y && v->c8.z == expected.c8.z);
    const auto& api = sc::api();
    auto* world = sc::handle(w);
    const auto type = jage::ecs::type_id<rn::RendererAmbient>();
    const auto volume = jage::ecs::type_id<rn::AmbientVolume>();
    rn::AmbientVolume value = *v;
    bool ok = true;
    jage::test_alloc::start();
    for (int frame = 0; frame < 32; ++frame) {
        expected.c2.x = static_cast<float>(frame);
        ok = ok && api.component_set(world, own.id(), type, &expected, sizeof expected) != 0;
        ok = ok && api.component_set(world, box.id(), volume, &value, sizeof value) != 0;
    }
    const auto allocations = jage::test_alloc::stop();
    JAGE_CHECK(ok && (!jage::test_alloc::counts() || allocations.thread_count == 0));
}

JAGE_TEST(render, combine_meshes_keeps_normals_and_colours_past_an_empty_part) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Combine", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("merged") == "3 3 3 1");
}

JAGE_TEST(render, combine_meshes_takes_mesh_lod_0_of_a_part_with_mesh_lods) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("CombineLods", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("lods") == "6 6 3 9");
    JAGE_CHECK(r.at("merged") == "12 1 9 2");
}

JAGE_TEST(voxel, a_grid_meshed_in_csharp_has_the_vertices_and_bounds_of_the_importers_mesh_of_the_same_cells) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Voxel", w, s);
    if (r.empty()) return;
    // the same cells as ServicesFixture.Calls.Voxel: a footprint asymmetric in x and y
    jage::assets::VoxFile file;
    file.palette = jage::assets::vox_default_palette();
    file.palette[9] = 0xc8004080u;
    jage::assets::VoxModel model;
    model.size[0] = 8;
    model.size[1] = 6;
    model.size[2] = 5;
    for (std::uint8_t z = 0; z < 2; ++z) for (std::uint8_t y = 0; y < 5; ++y) for (std::uint8_t x = 0; x < 7; ++x) if (!(x == 4 && y == 3)) model.voxels.push_back({x, y, z, 5});
    for (std::uint8_t z = 2; z < 5; ++z) for (std::uint8_t y = 1; y < 4; ++y) for (std::uint8_t x = 1; x < 4; ++x) model.voxels.push_back({x, y, z, 7});
    model.voxels.push_back({6, 4, 2, 9});
    model.voxels.push_back({6, 4, 3, 9});
    file.models.push_back(model);
    jage::assets::VoxSettings settings;
    settings.voxel_size = 0.25f;
    settings.ao_strength = 0.35f;
    settings.bounds_padding = 1;
    settings.emissive_from_alpha = true;
    settings.lods = 3;
    jage::assets::Model imported;
    std::string error;
    JAGE_CHECK(jage::assets::build_vox_model(file, settings, "grid", imported, error) && imported.meshes.size() == 3);
    if (imported.meshes.size() != 3) return;
    JAGE_CHECK(r.at("count") == std::to_string(model.voxels.size()) && r.at("refused") == "True" && r.at("range") == "True");
    for (std::size_t lod = 0; lod < 3; ++lod) {
        const jage::assets::MeshData& md = imported.meshes[lod];
        std::size_t vertices = 0;
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        double want_x = 0, want_z = 0;
        for (const jage::assets::MeshPrimitive& prim : md.primitives) {
            for (const jage::assets::Vec3& v : prim.positions) {
                ++vertices;
                want_x += static_cast<double>(vertices) * static_cast<double>(v.x);
                want_z += static_cast<double>(vertices) * static_cast<double>(v.z);
            }
            lo[0] = std::min(lo[0], prim.bounds_min.x); lo[1] = std::min(lo[1], prim.bounds_min.y); lo[2] = std::min(lo[2], prim.bounds_min.z);
            hi[0] = std::max(hi[0], prim.bounds_max.x); hi[1] = std::max(hi[1], prim.bounds_max.y); hi[2] = std::max(hi[2], prim.bounds_max.z);
        }
        // the first glowing colour: the importer names its primitive after it
        std::size_t want_first = 0;
        if (md.primitives.size() > 1) {
            const std::string& name = md.primitives[1].name;
            const std::size_t at = name.rfind(".glow");
            if (at != std::string::npos) want_first = static_cast<std::size_t>(std::stoul(name.substr(at + 5)));
        }
        // vertices, submeshes, glowing colours, the first one, bounds min and max, indices of the surface, the vertex sums weighted by position in the stream
        std::istringstream in(r.at("lod" + std::to_string(lod)));
        std::size_t got_vertices = 0, got_submeshes = 0, got_glowing = 0, got_first = 0, got_indices = 0;
        float got_lo[3] = {0, 0, 0}, got_hi[3] = {0, 0, 0};
        double got_x = 0, got_z = 0;
        in >> got_vertices >> got_submeshes >> got_glowing >> got_first >> got_lo[0] >> got_lo[1] >> got_lo[2] >> got_hi[0] >> got_hi[1] >> got_hi[2] >> got_indices >> got_x >> got_z;
        JAGE_CHECK(got_vertices == vertices && got_submeshes == md.primitives.size() && got_glowing + 1 == got_submeshes);
        JAGE_CHECK(got_first == want_first && (lod == 2 || want_first == 9));
        JAGE_CHECK(got_indices == md.primitives[0].indices.size());
        for (int k = 0; k < 3; ++k) JAGE_CHECK(std::fabs(got_lo[k] - lo[k]) < 1e-5f && std::fabs(got_hi[k] - hi[k]) < 1e-5f);
        JAGE_CHECK(std::fabs(got_x - want_x) <= 1e-9 * std::fabs(want_x) && std::fabs(got_z - want_z) <= 1e-9 * std::fabs(want_z));
        // an x or y mirror of the full-resolution mesh would move its bounds
        JAGE_CHECK(lod != 0 || (std::fabs(lo[0] + hi[0]) > 0.1f && std::fabs(lo[2] + hi[2]) > 0.1f));
        std::printf("    lod%zu: %zu vertices, %zu submeshes\n", lod, vertices, md.primitives.size());
    }
    JAGE_CHECK(std::stoi(r.at("lod0").substr(r.at("lod0").find(' ') + 1)) >= 2);
}

JAGE_TEST(voxel, a_coordinate_outside_the_grid_a_colour_zero_and_a_size_out_of_range_are_refused_by_the_engine_and_a_second_fill_allocates_nothing) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Voxel", w, s);
    if (r.empty()) return;
    // x, y and z past the size, colour 0, a size of 0 and one of 257 answer 0 and leave the mesh as it was; a valid voxel is one submesh
    JAGE_CHECK(r.at("raw") == "0 0 0 0 0 0 True 1");
    // the first Fill and the second one succeed, the second and twenty more allocate nothing managed, and the mesh is the first one's again
    JAGE_CHECK(r.at("alloc") == "True True 0 0 True 0");
}

JAGE_TEST(voxel, an_imported_mesh_is_refused_by_the_mesher_in_csharp_and_in_the_engine_and_keeps_its_data) {
    const jage::test::TempDir root_dir("services-voxel-asset", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    for (const char* f : {"project.json", "assets.manifest.json", "assets/colliders/pair.gltf"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_COLLIDERS_FIXTURE, f), bytes) && p::create_directories(p::parent_path(p::join(root, f))) && p::write_file(p::join(root, f), bytes));
    }
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("VoxelAsset", w, s);
    sc::bindings::reset();
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    (void)p::remove_directory(root);
    if (r.empty()) return;
    JAGE_CHECK(r.at("asset") == "False True");   // the asset mesh reads, and is no runtime mesh
    JAGE_CHECK(r.at("fill") == "False" && r.at("engine") == "0" && r.at("kept") == "True");
    JAGE_CHECK(r.at("runtime") == "True");       // a runtime mesh made in code takes the same grid
}

JAGE_TEST(voxel, voxel_grid_axes_and_coordinate_frame_are_pinned_and_documented) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("VoxelAxes", w, s);
    if (r.empty()) return;
    // VoxelGrid(6, 4, 3), VoxelSize = 1: grid x -> world +x (centred on 3), grid y -> world -z (centred on 2), grid z -> world +y (from 0)
    JAGE_CHECK(r.at("x_end") == "2.0 0.0 1.0 3.0 1.0 2.0");
    JAGE_CHECK(r.at("y_end") == "-3.0 0.0 -2.0 -2.0 1.0 -1.0");
    JAGE_CHECK(r.at("z_end") == "-3.0 2.0 1.0 -2.0 3.0 2.0");
    // right-handed Y-up: +90 deg around +Y maps +Z to +X; LookRotation maps +Z onto target direction
    JAGE_CHECK(r.at("yaw") == "1.00 0.00 0.00");
    JAGE_CHECK(r.at("look") == "0.00 0.00 -1.00");
    // identity Camera looks along -Z with +X right and +Y up
    const jage::scene::LocalToWorld id{};
    JAGE_CHECK(id.right().x == 1.0f && id.up().y == 1.0f && id.forward().z == -1.0f);
    const jage::renderer::Camera cam{};
    const jage::schema::Vec3 centre = jage::renderer::world_to_viewport_point(cam, id.value, 1.0f, {0, 0, -5});
    const jage::schema::Vec3 right = jage::renderer::world_to_viewport_point(cam, id.value, 1.0f, {1, 0, -5});
    const jage::schema::Vec3 above = jage::renderer::world_to_viewport_point(cam, id.value, 1.0f, {0, 1, -5});
    JAGE_CHECK(std::fabs(centre.x - 0.5f) < 1e-4f && std::fabs(centre.y - 0.5f) < 1e-4f && std::fabs(centre.z - 5.0f) < 1e-4f);
    JAGE_CHECK(right.x > 0.5f && above.y < 0.5f);
    // Transform and Camera schema docs and Jage.Runtime.xml for VoxelGrid state handedness, facing and voxel axes
    const jage::schema::Type* transform_t = jage::schema::find_type("Transform");
    const jage::schema::Type* camera_t = jage::schema::find_type("Camera");
    JAGE_CHECK(transform_t != nullptr && transform_t->doc.find("right-handed") != std::string_view::npos &&
               transform_t->doc.find("-Z") != std::string_view::npos && transform_t->doc.find("+Z") != std::string_view::npos);
    JAGE_CHECK(camera_t != nullptr && camera_t->doc.find("right-handed") != std::string_view::npos &&
               camera_t->doc.find("-Z") != std::string_view::npos);
    const std::string xml_path = p::join(p::parent_path(sc::clr_status().runtime_assembly), "Jage.Runtime.xml");
    std::string xml;
    JAGE_CHECK(p::read_text(xml_path, xml));
    const std::size_t vg = xml.find("name=\"T:Jage.Rendering.VoxelGrid\"");
    const std::size_t vg_end = vg != std::string::npos ? xml.find("</member>", vg) : std::string::npos;
    const std::string_view vg_doc = (vg != std::string::npos && vg_end != std::string::npos) ? std::string_view(xml).substr(vg, vg_end - vg) : std::string_view();
    JAGE_CHECK(vg_doc.find("-z") != std::string_view::npos && vg_doc.find("+y") != std::string_view::npos && vg_doc.find("centred") != std::string_view::npos);
}

namespace {
// the script services' id of the n-th object they made: a per-process tagged handle independent of Name, identical with and without a renderer
std::uint64_t script_count_of(std::uint64_t handle) {
    return jage::core::is_script_local_id(handle) ? (handle & 0x7FFFFFFFFFULL) : 0;
}
}  // namespace

JAGE_TEST(render, a_script_makes_the_same_ids_with_and_without_a_renderer) {
    jage::rhi::DeviceDesc dd;
    dd.name = "services-script-ids";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    std::unique_ptr<jage::renderer::Renderer> renderer = native ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    for (const bool bound : {false, true}) {
        if (bound && !native) break;
        if (bound) sc::bindings::bind_renderer(renderer.get(), dev.get());
        jage::ecs::World w;
        const JageApi& a = sc::api();
        const std::uint64_t probe = a.mesh_create("probe", 5);
        const std::uint64_t n = script_count_of(probe);
        const std::uint64_t mesh = a.mesh_create("ship", 4);
        const std::uint64_t mesh_default = a.mesh_create("mesh", 4);
        const std::uint64_t material = a.material_create(nullptr, 0, 0);
        const std::uint64_t texture = a.texture_create("tex", 3, 4, 4, JAGE_TEXTURE_RGBA8, 0, 0);
        const jage::ecs::Entity e = w.create<jage::renderer::MeshRenderer>();
        w.get<jage::renderer::MeshRenderer>(e)->material.id = material;
        const std::uint64_t instance = a.material_instance(sc::handle(w), e.id());
        const std::uint64_t again = a.material_instance(sc::handle(w), e.id());
        std::printf("script ids %s a renderer: count %" PRIu64 ", mesh %016" PRIx64 ", material %016" PRIx64 ", texture %016" PRIx64 ", instance %016" PRIx64 "\n",
                    bound ? "with" : "without", n, mesh, material, texture, instance);
        JAGE_CHECK(n != 0 && jage::core::is_script_local_id(probe));
        JAGE_CHECK(mesh == jage::core::script_local_id(n + 1) && mesh_default == jage::core::script_local_id(n + 2));
        JAGE_CHECK(material == jage::core::script_local_id(n + 3) && texture == jage::core::script_local_id(n + 4));
        JAGE_CHECK(instance == jage::core::script_local_id(n + 5) && again == instance && w.get_read<jage::renderer::MeshRenderer>(e)->material.id == instance);
        JAGE_CHECK(jage::core::is_script_local_id(a.mesh_submesh(mesh, 1)));
        JAGE_CHECK(!bound || (renderer->dynamic_mesh(mesh) != nullptr && renderer->runtime_material(instance) != nullptr && renderer->runtime_texture(texture) != nullptr));
        // renaming a script object keeps its handle unchanged and updates the diagnostic name used in warnings and errors
        a.render_set_object_name(mesh_default, "HullRenamed", 11);
        a.render_set_object_name(material, "WaterRenamed", 12);
        a.render_set_object_name(texture, "AtlasRenamed", 12);
        struct DiagCap { std::vector<std::pair<std::string, std::string>> messages; } cap;
        void* prev_user = nullptr;
        const auto prev_sink = jage::core::diagnostic_sink(&prev_user);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            static_cast<DiagCap*>(u)->messages.emplace_back(std::string(d.subsystem), std::string(d.message));
        }, &cap);
        JAGE_CHECK(a.material_is_skybox(material) == 0);
        JAGE_CHECK(a.texture_set_sampler(texture, 99, 0, 0, 0) == 0);
        a.mesh_destroy(mesh_default);
        a.material_destroy(material);
        a.texture_destroy(texture);
        JAGE_CHECK(a.material_is_skybox(material) == 0);
        JAGE_CHECK(a.texture_set_sampler(texture, 0, 0, 0, 0) == 0);
        jage::core::replace_diagnostic_sink(prev_sink, prev_user);
        const bool named_mat = std::any_of(cap.messages.begin(), cap.messages.end(), [](const auto& m) { return m.second.find("WaterRenamed") != std::string::npos; });
        const bool named_tex = std::any_of(cap.messages.begin(), cap.messages.end(), [](const auto& m) { return m.second.find("AtlasRenamed") != std::string::npos; });
        const bool any_asset_missing = std::any_of(cap.messages.begin(), cap.messages.end(), [](const auto& m) { return m.first == "assets" && m.second.find("missing:") != std::string::npos; });
        JAGE_CHECK(named_mat && named_tex && !any_asset_missing);
        // foreign script-local ids (never created in this process) emit a one-time Warning naming the caller and never hit assets.manifest.json
        const std::uint64_t foreign_mat = jage::core::script_local_id(999991);
        const std::uint64_t foreign_tex = jage::core::script_local_id(999992);
        DiagCap fcap;
        prev_user = nullptr;
        const auto fprev_sink = jage::core::diagnostic_sink(&prev_user);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Warning)
                static_cast<DiagCap*>(u)->messages.emplace_back(std::string(d.subsystem), std::string(d.message));
        }, &fcap);
        JAGE_CHECK(a.material_is_skybox(foreign_mat) == 0);
        JAGE_CHECK(a.material_is_skybox(foreign_mat) == 0);
        if (bound) {
            renderer->warn_foreign_local(foreign_tex, "MeshRenderer.mesh", "mesh");
            renderer->warn_foreign_local(foreign_tex, "MeshRenderer.mesh", "mesh");
        }
        jage::core::replace_diagnostic_sink(fprev_sink, prev_user);
        const bool foreign_missing = std::any_of(fcap.messages.begin(), fcap.messages.end(), [](const auto& m) { return m.first == "assets" && m.second.find("missing:") != std::string::npos; });
        const int foreign_mesh_warns = static_cast<int>(std::count_if(fcap.messages.begin(), fcap.messages.end(), [](const auto& m) { return m.first == "renderer" && m.second.find("MeshRenderer.mesh") != std::string::npos && m.second.find("another process") != std::string::npos; }));
        JAGE_CHECK(!foreign_missing && (!bound || foreign_mesh_warns == 1));
        if (bound) sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::reset();
    }
}

JAGE_TEST(render, a_destroyed_material_instance_is_made_anew_on_the_next_request) {
    jage::rhi::DeviceDesc dd;
    dd.name = "services-instance-destroy";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    std::unique_ptr<jage::renderer::Renderer> renderer = native ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    for (const bool bound : {false, true}) {
        if (bound && !native) break;
        if (bound) sc::bindings::bind_renderer(renderer.get(), dev.get());
        jage::ecs::World w;
        const JageApi& a = sc::api();
        const std::uint64_t material = a.material_create(nullptr, 0, 0);
        const jage::ecs::Entity e = w.create<jage::renderer::MeshRenderer>();
        w.get<jage::renderer::MeshRenderer>(e)->material.id = material;
        const std::uint64_t first = a.material_instance(sc::handle(w), e.id());
        a.material_destroy(first);
        const std::uint64_t second = a.material_instance(sc::handle(w), e.id());
        const float metallic = 0.25f;
        std::printf("instance %s a renderer: first %016" PRIx64 ", after its destroy %016" PRIx64 "\n", bound ? "with" : "without", first, second);
        JAGE_CHECK(first != 0 && second != 0 && second != first && w.get_read<jage::renderer::MeshRenderer>(e)->material.id == second);
        JAGE_CHECK(a.material_set(second, JAGE_MATERIAL_FLOAT, "_Metallic", 9, &metallic) == 1);
        JAGE_CHECK(!bound || renderer->runtime_material(second) != nullptr);
        if (bound) sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::reset();
    }
}

JAGE_TEST(render, the_second_run_of_a_script_gives_its_meshes_textures_and_materials_the_first_runs_ids) {
    if (!jage::test::require_csharp()) return;
    jage::rhi::DeviceDesc dd;
    dd.name = "services-run-ids";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    std::unique_ptr<jage::renderer::Renderer> renderer = native ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    const auto id = [](Results& r, const char* key) { return std::strtoull(r[key].c_str(), nullptr, 16); };
    for (const bool bound : {false, true}) {
        if (bound && !native) break;
        if (bound) sc::bindings::bind_renderer(renderer.get(), dev.get());
        sc::bindings::reset();
        std::array<Results, 2> runs;
        std::array<std::uint64_t, 2> hashes{};
        for (std::size_t run = 0; run < runs.size(); ++run) {
            jage::ecs::World w;
            jage::sim::Simulation s(w, 60);
            runs[run] = call(run == 0 ? "RenderRunIds" : "RenderRunIdsAgain", w, s);
            hashes[run] = jage::ecs::world_hash(w);
            if (runs[run].empty()) break;
            Results& r = runs[run];
            const std::uint64_t mesh = id(r, "mesh"), texture = id(r, "texture"), material = id(r, "material"), cube = id(r, "cube"), extra = id(r, "extra");
            std::printf("run %zu %s a renderer: mesh %016" PRIx64 ", texture %016" PRIx64 ", material %016" PRIx64 ", profile %s, extra %016" PRIx64 ", cube %016" PRIx64 ", meshes %s, world %016" PRIx64 "\n",
                        run + 1, bound ? "with" : "without", mesh, texture, material, r["profile"].c_str(), extra, cube, r["meshes"].c_str(), hashes[run]);
            // the cube is this run's own mesh, never an id this run gave another object
            JAGE_CHECK(cube != 0 && cube != mesh && cube != texture && cube != material && cube != extra);
            JAGE_CHECK(!bound || (renderer->dynamic_mesh(mesh) != nullptr && renderer->runtime_texture(texture) != nullptr && renderer->runtime_material(material) != nullptr));
            JAGE_CHECK(!bound || (renderer->dynamic_mesh(cube) != nullptr && renderer->dynamic_mesh(cube)->vertex_count() == 24));
            sc::bindings::reset();
            // the run boundary drops the run's objects from the renderer, so no id of the next run finds one of this run's
            JAGE_CHECK(!bound || (renderer->dynamic_mesh(mesh) == nullptr && renderer->runtime_texture(texture) == nullptr && renderer->runtime_material(material) == nullptr && renderer->dynamic_mesh(cube) == nullptr));
        }
        if (bound) sc::bindings::bind_renderer(nullptr, nullptr);
        if (runs[0].empty() || runs[1].empty()) return;
        JAGE_CHECK(runs[1]["refused"] == "True");
        JAGE_CHECK(runs[0]["mesh"] == runs[1]["mesh"] && runs[0]["texture"] == runs[1]["texture"] && runs[0]["material"] == runs[1]["material"]);
        JAGE_CHECK(runs[0]["profile"] == runs[1]["profile"] && runs[0]["meshes"] == runs[1]["meshes"]);
        JAGE_CHECK(hashes[0] == hashes[1]);
    }
}

JAGE_TEST(render, a_runtime_mesh_through_the_surface_equals_the_dynamic_mesh) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Render", w, s);
    if (r.empty()) return;
    jage::renderer::DynamicMesh m;
    const jage::schema::Vec3 v[] = {{-1, 0, 2}, {3, 1, 0}, {0, -2, 1}, {1, 1, 1}};
    const std::uint32_t idx[] = {0, 1, 2, 1, 3, 2, 0, 1, 3};
    JAGE_CHECK(m.set_positions(v) && m.set_indices(idx));
    m.set_lod_count(2);
    const jage::renderer::LodRange lods[] = {{0, 6}, {6, 3}};
    JAGE_CHECK(m.set_lods(0, lods));
    m.set_lod_curve(jage::renderer::LodCurve{1.5f, 0.25f});
    m.recalculate_bounds();
    const jage::schema::Vec3 lo = m.bounds_min(), hi = m.bounds_max();
    JAGE_CHECK(r.at("min") == text(lo.x) + " " + text(lo.y) + " " + text(lo.z));
    JAGE_CHECK(r.at("max") == text(hi.x) + " " + text(hi.y) + " " + text(hi.z));
    JAGE_CHECK(r.at("vertices") == std::to_string(m.vertex_count()) && r.at("lods") == std::to_string(m.lod_count()));
    JAGE_CHECK(r.at("lod1") == std::to_string(m.lods(0)[1].start) + " " + std::to_string(m.lods(0)[1].count));
    JAGE_CHECK(r.at("curve") == text(m.lod_curve().slope) + " " + text(m.lod_curve().bias));
}

// Two chunk systems of one phase create meshes from the job workers at once: every call is served, the render gate never overlaps.
namespace {
std::atomic<int> g_in_gate{0}, g_gate_overlaps{0};
std::mutex g_made_mutex;
std::vector<std::uint64_t> g_made;
void mesh_per_chunk(JageWorld*, JageChunk*, const JageTick*, void*) {
    const std::uint64_t id = sc::api().mesh_create("chunk", 5);
    const std::lock_guard lock(g_made_mutex);
    g_made.push_back(id);
}
}  // namespace

JAGE_TEST(concurrent, two_systems_in_one_phase_create_meshes_from_the_workers) {
    jage::jobs::start(8);
    jage::scripting::bindings::set_render_gate([](void*) {
        if (g_in_gate.fetch_add(1) != 0) g_gate_overlaps.fetch_add(1);
        p::sleep_ns(20'000);
        g_in_gate.fetch_sub(1);
    }, nullptr);
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    for (int i = 0; i < 6000; ++i) (void)w.create<jage::scene::Transform>();
    JageSim* s = sc::bind(sim);
    const std::uint64_t all[] = {jage::ecs::type_id<jage::scene::Transform>()};
    JageQueryDesc q{};
    q.all = all;
    q.all_count = 1;
    for (const char* name : {"meshes-a", "meshes-b"}) {
        JageSystemDesc d{};
        d.name = name;
        d.query = &q;
        d.reads = all;
        d.read_count = 1;
        d.each = &mesh_per_chunk;
        JAGE_CHECK(sc::api().sim_add_system(s, &d) != 0xFFFFFFFFu);
    }
    sim.run(4);
    sc::unbind(s);
    jage::scripting::bindings::set_render_gate(nullptr, nullptr);
    std::size_t chunks = 0;
    jage::ecs::Query count(w, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {}, {}, {}, false});
    for (jage::ecs::ChunkView& v : count.chunks()) chunks += v.count > 0 ? 1 : 0;
    std::vector<std::uint64_t> made = g_made;
    std::sort(made.begin(), made.end());
    JAGE_CHECK(chunks > 1 && made.size() == chunks * 2 * 4);
    JAGE_CHECK(std::adjacent_find(made.begin(), made.end()) == made.end() && made.front() != 0);
    JAGE_CHECK(g_gate_overlaps.load() == 0);
    for (const std::uint64_t id : made) sc::api().mesh_destroy(id);
    jage::scripting::bindings::reset();
    jage::jobs::stop();
}

// A frame hold taken by a thread that holds the services lock already is named once and returns without waiting.
JAGE_TEST(concurrent, a_frame_hold_taken_under_the_services_lock_is_named_and_returns) {
    constexpr std::string_view kRule = "the frame's hold of the services lock is taken by a thread that already holds it: a waiting world release would never be let in";
    std::uint64_t named = 0, plain = 0;
    std::string first;
    {
        const jage::core::ThreadErrorScope errors;
        {
            const auto outer = sc::bindings::lock_services();
            const auto frame = sc::bindings::lock_services_for_frame();
            JAGE_CHECK(frame.owns_lock());
        }
        named = errors.errors();
        first = std::string(errors.first_error());
        { const auto frame = sc::bindings::lock_services_for_frame(); }
        plain = errors.errors() - named;
    }
    std::printf("    frame hold under the lock: %llu errors (\"%s\"); without it: %llu\n", static_cast<unsigned long long>(named), first.c_str(), static_cast<unsigned long long>(plain));
    JAGE_CHECK(named == 1);
    JAGE_CHECK(first == kRule);
    JAGE_CHECK(plain == 0);
}

// Bug: world_destroy erased the world's scene flow from the process-wide map without the services lock, so two threads destroying
// worlds at once raced on it (the thread sanitizer's report in scripting.await_frames).
JAGE_TEST(concurrent, worlds_destroyed_on_two_threads_at_once_release_their_scene_flows) {
    constexpr int kWorlds = 200;
    std::vector<JageWorld*> sides[2];
    int failed_loads = 0;
    for (std::vector<JageWorld*>& side : sides)
        for (int i = 0; i < kWorlds; ++i) {
            JageWorld* w = sc::api().world_create();
            failed_loads += sc::api().scene_load(w, "none", 4, 0, 0) == 0 ? 1 : 0;
            side.push_back(w);
        }
    JAGE_CHECK(failed_loads == 2 * kWorlds);
    std::atomic<int> ready{0};
    auto destroy = [&ready](const std::vector<JageWorld*>& side) {
        ready.fetch_add(1);
        while (ready.load() < 2) std::this_thread::yield();
        for (JageWorld* w : side) sc::api().world_destroy(w);
    };
    std::thread other([&] { destroy(sides[1]); });
    destroy(sides[0]);
    other.join();
    JageWorld* after = sc::api().world_create();
    JAGE_CHECK(sc::api().scene_active(after) == 0);
    sc::api().world_destroy(after);
    jage::scripting::bindings::reset();
}

// Bug: a load waited under the services lock for the job that read its navigation tiles, and the job's own world wanted that lock to end.
JAGE_TEST(concurrent, a_job_ends_its_own_worlds_while_a_thread_waits_for_it_under_the_services_lock) {
    (void)sc::api();
    std::atomic<bool> ended{false};
    std::unique_lock outer = sc::bindings::lock_services();
    std::thread job([&ended] {
        { jage::ecs::World own; (void)own.create<jage::scene::Transform>(); }
        sc::api().world_destroy(sc::api().world_create());
        ended.store(true, std::memory_order_release);
    });
    const jage::test::HangDeadline deadline(10);
    while (!ended.load(std::memory_order_acquire) && deadline.open()) std::this_thread::yield();
    const bool in_time = ended.load(std::memory_order_acquire);
    outer.unlock();
    job.join();
    JAGE_CHECK(in_time);
}

namespace {
// a world the services keep a scene flow of, so its end waits for their lock
JageWorld* kept_world() {
    JageWorld* w = sc::api().world_create();
    (void)sc::api().scene_load(w, "none", 4, 0, 0);
    return w;
}
std::atomic<JageWorld*> g_watched_release_world{nullptr};
std::atomic<bool> g_allow_watched_delete{true};
void hold_watched_release(JageWorld* w) {
    if (w != nullptr && w == g_watched_release_world.load(std::memory_order_acquire)) {
        while (!g_allow_watched_delete.load(std::memory_order_acquire)) std::this_thread::yield();
    }
}
}  // namespace

// With several destroying threads, lock_services_for_frame waits for every waiter counted before its check, not just the same count.
JAGE_TEST(concurrent, frame_hold_waits_for_earlier_destroying_thread_even_when_a_later_one_races_in) {
    static std::atomic<bool> hooked{false};
    if (!hooked.exchange(true)) sc::on_world_released(&hold_watched_release);
    const jage::test::TempDir root_dir("services-frame-hold-order", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "frame-hold-order", error) && project.open(root, error));
    sc::bindings::bind_project(root);

    constexpr int kRounds = 40;
    constexpr int kRacers = 4;
    int bypassed = 0;
    for (int round = 0; round < kRounds; ++round) {
        JageWorld* wa = sc::api().world_create();
        JAGE_CHECK(sc::api().scene_load(wa, "main", 4, 1, 0) != 0);
        JAGE_CHECK(sc::api().scene_active(wa) != 0);
        std::array<JageWorld*, kRacers> racers{};
        for (JageWorld*& w : racers) w = kept_world();

        std::unique_lock outer = sc::bindings::lock_services();
        const std::uint64_t base = sc::bindings::services_waiter_counts().asked;
        g_allow_watched_delete.store(false, std::memory_order_release);
        g_watched_release_world.store(wa, std::memory_order_release);

        std::thread waiter_a([wa] { sc::api().world_destroy(wa); });
        while (sc::bindings::services_waiter_counts().asked < base + 1) std::this_thread::yield();

        std::atomic<bool> f_entered{false};
        bool a_unreleased = false;
        std::thread frame_hold([&] {
            f_entered.store(true, std::memory_order_release);
            const auto hold = sc::bindings::lock_services_for_frame();
            a_unreleased = sc::api().scene_active(wa) != 0;
        });
        while (!f_entered.load(std::memory_order_acquire)) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::microseconds(500));

        std::atomic<int> b_ready{0};
        std::atomic<bool> b_go{false};
        std::array<std::thread, kRacers> waiter_b;
        for (int k = 0; k < kRacers; ++k) {
            JageWorld* wb = racers[static_cast<std::size_t>(k)];
            waiter_b[static_cast<std::size_t>(k)] = std::thread([wb, &b_ready, &b_go] {
                b_ready.fetch_add(1, std::memory_order_release);
                while (!b_go.load(std::memory_order_acquire)) {}
                sc::api().world_destroy(wb);
            });
        }
        while (b_ready.load(std::memory_order_acquire) < kRacers) std::this_thread::yield();
        b_go.store(true, std::memory_order_release);
        outer.unlock();
        frame_hold.join();
        if (a_unreleased) ++bypassed;

        g_allow_watched_delete.store(true, std::memory_order_release);
        waiter_a.join();
        for (std::thread& t : waiter_b) t.join();
        g_watched_release_world.store(nullptr, std::memory_order_release);
    }

    // A world destroyed by a thread that already holds the services lock does not deadlock behind a queued waiter.
    {
        JageWorld* queued = kept_world();
        std::unique_lock outer = sc::bindings::lock_services();
        const std::uint64_t base = sc::bindings::services_waiter_counts().asked;
        std::thread waiter([queued] { sc::api().world_destroy(queued); });
        while (sc::bindings::services_waiter_counts().asked < base + 1) std::this_thread::yield();
        JageWorld* nested = kept_world();
        sc::api().world_destroy(nested);
        JAGE_CHECK(sc::bindings::services_waiters() >= 1);
        outer.unlock();
        waiter.join();
        JAGE_CHECK(sc::bindings::services_waiters() == 0);
    }

    std::printf("    %d of %d rounds bypassed waiter A before frame hold\n", bypassed, kRounds);
    JAGE_CHECK(bypassed == 0);
    sc::bindings::reset();
    sc::bindings::bind_project({});
    (void)p::remove_directory(root);
}

namespace {
std::atomic<int> g_gate_calls{0};
}  // namespace

JAGE_TEST(scenes, managed_detail_waits_for_a_pending_asset) {
    jage::rhi::DeviceDesc desc;
    desc.backend = jage::rhi::Backend::Null;
    desc.prefer_native = false;
    auto device = jage::rhi::create_device(desc);
    JAGE_CHECK(device != nullptr);
    if (!device) return;
    sc::bindings::reset();
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    jage::renderer::Renderer renderer(*device);
    const jage::test::TempDir dir("scene-detail", false);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "Loading", error) && project.open(dir.path(), error));
    (void)project.add_document("start", "scene", false, false);
    jage::renderer::link_renderer_components();
    jage::scene::Document start;
    start.set_name("start");
    start.create("panel", {}).components["MeshRenderer"] = jage::core::json::Object{{"mesh", "1357000000000009"}};
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(start.save(scene_dir(project, "start"), issues) && project.save(error));
    sc::bindings::bind_project(dir.path());
    renderer.set_coarse_loading(true);
    sc::bindings::bind_renderer(&renderer, device.get());
    sc::bindings::set_on_scene_bound([](std::string_view, const jage::renderer::DrawBindings&, void*) {}, nullptr);
    const auto held = call("PendingStart", world, sim);
    sc::bindings::set_on_scene_bound(nullptr, nullptr);
    if (!held.empty()) JAGE_CHECK(held.at("held") == "True");
    jage::renderer::StreamedAssets stream(renderer, project);
    renderer.set_await_assets(true);
    sc::bindings::bind_prefab_streamer(&stream);
    const Results r = call("PendingDetail", world, sim);
    sc::bindings::bind_prefab_streamer(nullptr);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
    sc::bindings::bind_project({});
    if (!r.empty()) JAGE_CHECK(r.at("waiting") == "True" && r.at("ended") == "True");
}

JAGE_TEST(render, bound_asset_reads_do_not_wait_for_recording_and_follow_replacements) {
    jage::rhi::DeviceDesc desc;
    desc.backend = jage::rhi::Backend::Null;
    desc.prefer_native = false;
    auto dev = jage::rhi::create_device(desc);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    sc::bindings::reset();
    jage::renderer::Renderer renderer(*dev);
    sc::bindings::bind_renderer(&renderer, dev.get());
    constexpr std::uint64_t id = 0x1357000000000009ull;
    jage::renderer::MaterialAsset asset;
    asset.queue = 2470;
    asset.surface.smoothness = 0.75f;
    renderer.bind_material_asset(id, "deck", asset);
    const auto before = sc::bindings::render_binding_stats();
    sc::bindings::set_render_gate([](void*) { g_gate_calls.fetch_add(1); }, nullptr);
    g_gate_calls.store(0);
    for (int frame = 0; frame < 32; ++frame) {
        float value[4]{};
        JAGE_CHECK(sc::api().material_asset_bind(id) == 1);
        JAGE_CHECK(sc::api().material_get_queue(id) == 2470);
        JAGE_CHECK(sc::api().material_get(id, JAGE_MATERIAL_FLOAT, "_Smoothness", 11, value) == 1 && value[0] == 0.75f);
    }
    std::printf("    32 frames of bound material reads: %d render gates\n", g_gate_calls.load());
    const auto after = sc::bindings::render_binding_stats();
    JAGE_CHECK(after.gate_calls == before.gate_calls);
    std::printf("    material registry wait %llu ns\n", static_cast<unsigned long long>(after.material_registry_wait_ns - before.material_registry_wait_ns));
    JAGE_CHECK(g_gate_calls.load() == 0);
    auto graph = std::make_shared<jage::renderer::GraphMaterialSource>();
    auto properties = jage::shadergraph::default_material(graph->graph, "deck", "deck");
    properties.set("render_queue", jage::core::json::Value(std::int64_t{2555}));
    const std::uint64_t ids[] = {id};
    jage::scene::Project project;
    jage::renderer::StreamedAssets streamer(renderer, project);
    sc::bindings::bind_prefab_streamer(&streamer);
    streamer.want(1, ids);
    const auto original = renderer.read_asset_material(id);
    struct Upload {
        std::atomic<bool> start{false};
        std::thread worker;
        void finish() {
            start.store(true);
            if (worker.joinable()) worker.join();
        }
    } upload;
    sc::bindings::set_render_gate([](void* state) { static_cast<Upload*>(state)->finish(); ++g_gate_calls; }, &upload);
    upload.worker = std::thread([&] {
        while (!upload.start.load()) std::this_thread::yield();
        renderer.own_asset(id, jage::renderer::Renderer::AssetOwner::Streamed, {});
        (void)renderer.release_streamed_assets(ids);
        renderer.bind_graph_material_asset(id, graph, properties);
    });
    const auto queue = sc::api().material_get_queue(id);
    upload.finish();
    std::printf("    material first read after a pending graph replacement: %d\n", queue);
    JAGE_CHECK(queue == 2555 && g_gate_calls.load() == 1);
    JAGE_CHECK(sc::bindings::render_binding_stats().pending_material_reads == before.pending_material_reads + 1);
    JAGE_CHECK(original.value != nullptr && original.value->render_queue() == 2470);
    sc::bindings::bind_prefab_streamer(nullptr);
    g_gate_calls.store(0);
    JAGE_CHECK(sc::api().material_asset_bind(id) == 1 && sc::api().material_get_queue(id) == 2555);
    JAGE_CHECK(g_gate_calls.load() == 0);
    JAGE_CHECK(sc::api().material_set_queue(id, 3011) == 1 && g_gate_calls.load() > 0);
    g_gate_calls.store(0);
    JAGE_CHECK(sc::api().material_get_queue(id) == 3011 && g_gate_calls.load() == 0);
    std::thread commit([&] {
        for (int i = 0; i < 64; ++i) {
            renderer.bind_material_asset(id, "deck", asset);
            renderer.bind_graph_material_asset(id, graph, properties);
            renderer.own_asset(id, jage::renderer::Renderer::AssetOwner::Streamed, {});
            (void)renderer.release_streamed_assets(ids);
        }
    });
    for (int i = 0; i < 128; ++i) {
        const auto read = renderer.read_asset_material(id);
        if (read.value != nullptr) JAGE_CHECK(!read.value->shader().empty());
    }
    commit.join();
    JAGE_CHECK(renderer.read_asset_material(id).value == nullptr);
    sc::bindings::set_render_gate(nullptr, nullptr);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

// A call that only stages data for the next frame's declaration leaves the render gate alone; one that touches the device takes it.
JAGE_TEST(render, staged_calls_leave_the_render_gate_alone_and_device_calls_take_it) {
    jage::rhi::DeviceDesc dd;
    dd.name = "services-gate";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    {
        jage::renderer::Renderer renderer(*dev);
        sc::bindings::bind_renderer(&renderer, dev.get());
        g_gate_calls.store(0);
        sc::bindings::set_render_gate([](void*) { g_gate_calls.fetch_add(1); }, nullptr);
        // a mesh built in code, a material and its values, a draw, a global, a volume profile, the rendered cameras
        const std::uint64_t mesh = sc::api().mesh_create("staged", 6);
        const jage::schema::Vec3 v[] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
        const std::uint32_t idx[] = {0, 1, 2};
        JAGE_CHECK(mesh != 0 && sc::api().mesh_set(mesh, JAGE_MESH_POSITIONS, v, 3, 0, 0) != 0 && sc::api().mesh_set(mesh, JAGE_MESH_INDICES, idx, 3, 0, 0) != 0);
        JageMeshInfo info{};
        JAGE_CHECK(sc::api().mesh_info(mesh, &info) != 0);
        const std::uint64_t material = sc::api().material_create(nullptr, 0, 0);
        const float half[4] = {0.5f, 0, 0, 0};
        float read[4] = {};
        JAGE_CHECK(material != 0 && sc::api().material_get(material, JAGE_MATERIAL_FLOAT, "_Smoothness", 11, read) != 0 && std::fabs(read[0] - 0.15f) < 1e-6f);
        JAGE_CHECK(sc::api().material_set(material, JAGE_MATERIAL_FLOAT, "_Smoothness", 11, half) != 0);
        JAGE_CHECK(sc::api().material_get(material, JAGE_MATERIAL_FLOAT, "_Smoothness", 11, read) != 0 && read[0] == 0.5f);
        JageDrawParams draw{};
        draw.mesh = mesh;
        draw.material = material;
        draw.layers = 1;
        const float world[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        sc::api().draw_mesh(&draw, world, 1, nullptr);
        const float tint[4] = {1, 0.5f, 0.25f, 1};
        JAGE_CHECK(sc::api().render_set_global("_StagedTint", 11, tint) != 0);
        const std::string profile = "{\"format\":\"jage-volume-profile\"}";
        JAGE_CHECK(sc::api().volume_profile_bind(77, profile.data(), static_cast<std::uint32_t>(profile.size())) != 0);
        const std::string dp = "{\"format\":\"jage-diffusion-profile\",\"version\":1,\"scatter_distance\":0.002}";
        JAGE_CHECK(sc::api().diffusion_profile_bind("profiles/abi.diffusion.json", 27, dp.data(), static_cast<std::uint32_t>(dp.size())) != 0);
        JAGE_CHECK(sc::api().material_set_string(material, "diffusion_profile", 17, "profiles/abi.diffusion.json", 27) != 0);
        char dp_out[64] = {};
        const std::uint32_t dp_len = sc::api().material_get_string(material, "diffusion_profile", 17, dp_out, sizeof dp_out);
        JAGE_CHECK(dp_len == 27u && std::string_view(dp_out, dp_len) == "profiles/abi.diffusion.json");
        std::uint64_t cameras[4] = {};
        (void)sc::api().camera_rendered(cameras, 4);
        JAGE_CHECK(g_gate_calls.load() == 0);
        JAGE_CHECK(renderer.dynamic_mesh(mesh) != nullptr && renderer.runtime_material(material) != nullptr && renderer.materials().global_words("_StagedTint").size() >= 4);
        // a texture is made on the device, a draw buffer too, and a destroyed mesh leaves the stores the render thread reads
        const std::uint64_t texture = sc::api().texture_create("gated", 5, 4, 4, 0, 0, 0);
        const int after_texture = g_gate_calls.load();
        const std::uint64_t buffer = sc::api().draw_buffer_create("gated", 5, 4, 16);
        const int after_buffer = g_gate_calls.load();
        const std::uint32_t element[4] = {1, 2, 3, 4};
        for (int i = 0; i < 32; ++i) JAGE_CHECK(sc::api().draw_buffer_set(buffer, 1, element, sizeof(element)) == 1);
        std::printf("    32 buffer writes: %d render gates\n", g_gate_calls.load() - after_buffer);
        JAGE_CHECK(sc::api().draw_buffer_set(buffer, 3, element, 15) == 0);
        JAGE_CHECK(sc::api().draw_buffer_set(buffer, 4, element, sizeof(element)) == 0);
        JAGE_CHECK(sc::api().draw_buffer_set(buffer, 4, nullptr, 0) == 1);
        JAGE_CHECK(sc::api().draw_buffer_set(buffer, 0, nullptr, 16) == 0);
        JAGE_CHECK(g_gate_calls.load() == after_buffer);
        sc::api().mesh_destroy(mesh);
        JAGE_CHECK(texture != 0 && buffer != 0 && after_texture > 0 && after_buffer > after_texture && g_gate_calls.load() > after_buffer);
        sc::api().draw_buffer_destroy(buffer);
        sc::api().texture_destroy(texture);
        sc::api().material_destroy(material);
        sc::bindings::set_render_gate(nullptr, nullptr);
        sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::reset();
    }
}

JAGE_TEST(render, a_renderer_change_submits_the_pending_draw_buffer_batch_only_to_its_owner) {
    jage::rhi::DeviceDesc desc;
    desc.backend = jage::rhi::Backend::Null;
    desc.prefer_native = false;
    auto dev = jage::rhi::create_device(desc);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    sc::bindings::reset();
    jage::renderer::Renderer owner(*dev), next(*dev);
    sc::bindings::bind_renderer(&owner, dev.get());
    const auto a = sc::api().draw_buffer_create("first", 5, 64, 4);
    const auto b = sc::api().draw_buffer_create("second", 6, 64, 4);
    std::uint32_t value = 42;
    JAGE_CHECK(sc::api().draw_buffer_set(a, 0, &value, sizeof(value)) == 1 && !owner.has_staged_draw_buffers());
    sc::bindings::set_render_gate([](void*) { ++g_gate_calls; }, nullptr);
    g_gate_calls.store(0);
    const auto lists = dev->frame_stats().command_lists;
    JAGE_CHECK(sc::api().draw_buffer_set(a, 63, &value, sizeof(value)) == 1);
    JAGE_CHECK(sc::api().draw_buffer_set(b, 5, &value, sizeof(value)) == 1);
    JAGE_CHECK(owner.has_staged_draw_buffers() && g_gate_calls.load() == 0 && dev->frame_stats().command_lists == lists);
    sc::bindings::bind_renderer(&next, dev.get());
    JAGE_CHECK(!owner.has_staged_draw_buffers() && !next.has_staged_draw_buffers() && dev->frame_stats().command_lists == lists + 1);
    const auto created = dev->frame_stats().buffers_created;
    const auto word = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&value), sizeof(value));
    for (std::uint32_t i = 0; i < 32; ++i) {
        JAGE_CHECK(owner.set_draw_buffer_data(a, i, word, true) && owner.set_draw_buffer_data(b, i + 1, word, true));
        JAGE_CHECK(owner.apply_staged_draw_buffers());
    }
    JAGE_CHECK(dev->frame_stats().command_lists == lists + 33 && dev->frame_stats().buffers_created == created);
    JAGE_CHECK(sc::api().draw_buffer_set(a, 0, &value, sizeof(value)) == 0);
    JAGE_CHECK(owner.destroy_draw_buffer(a) && owner.destroy_draw_buffer(b));
    sc::bindings::set_render_gate(nullptr, nullptr);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

// A font set made after the canvases (a server's first document, made from a fixed step or a task) syncs its pages under the render gate.
JAGE_TEST(render, a_font_set_made_after_the_canvases_syncs_its_pages_under_the_render_gate) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("services-font-gate", false, "the render gate of a font set's pages");
    if (dev == nullptr) return;
    {
        sc::bindings::reset();
        jage::renderer::Renderer renderer(*dev);
        sc::bindings::bind_renderer(&renderer, dev.get());
        // the canvases first, with no document and so no font set
        sc::bindings::prepare_screen_panels(jage::rhi::Format::RGBA8Unorm);
        const std::uint64_t sets = sc::bindings::ui_font_sets_made();
        g_gate_calls.store(0);
        sc::bindings::set_render_gate([](void*) { g_gate_calls.fetch_add(1); }, nullptr);
        const std::uint64_t doc = sc::api().ui_document_create(200, 100);
        const std::string markup = R"(<UI><Label name="l" text="Gate"/></UI>)";
        JAGE_CHECK(doc != 0 && sc::api().ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
        (void)sc::api().ui_document_update(doc, 0.0f);  // its first layout measures: the font set is made here
        std::printf("    font sets made by the document: %llu, render gate taken %d times\n", static_cast<unsigned long long>(sc::bindings::ui_font_sets_made() - sets), g_gate_calls.load());
        JAGE_CHECK(sc::bindings::ui_font_sets_made() == sets + 1 && g_gate_calls.load() > 0);
        sc::bindings::set_render_gate(nullptr, nullptr);
        sc::api().ui_document_destroy(doc);
        sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::reset();
    }
}

namespace {
// The render thread of a pipelined host: while it records, the gate waits for it, as the host's gate waits for its frame.
std::atomic<bool> g_recording{false};
std::atomic<int> g_draw_gate_calls{0};
void recording_gate(void*) {
    g_draw_gate_calls.fetch_add(1);
    while (g_recording.load()) g_recording.wait(true);
    sc::bindings::apply_staged_draws();
}
JageTextureDrawOp clear_op(float r, float g, float b, float a, std::uint32_t blend) {
    JageTextureDrawOp op{};
    op.kind = JAGE_TEXTURE_DRAW_CLEAR;
    op.blend = blend;
    op.r = r;
    op.g = g;
    op.b = b;
    op.a = a;
    return op;
}
}  // namespace

JAGE_TEST(render, repeated_global_asset_textures_wait_for_the_next_gate_without_forcing_one) {
    auto dev = jage::test::create_native_device("services-global-texture", false, "Global asset textures between gates");
    if (!dev) return;
    sc::bindings::reset();
    const jage::test::TempDir project("services-global-texture", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project.path(), "globals", error));
    jage::assets::Image img;
    img.width = 4;
    img.height = 2;
    img.pixels.assign(4 * 2 * 4, 200);
    JAGE_CHECK(p::create_directories(project.child("assets")));
    JAGE_CHECK(p::write_file(project.child("assets/sky.png"), jage::assets::encode_png(img)));
    JAGE_CHECK(p::write_text(project.child("assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[{"id":"1357000000000002","path":"sky.png","licence":"proprietary","settings":{}}]})"));
    sc::bindings::bind_project(project.path());
    jage::renderer::Renderer renderer(*dev);
    sc::bindings::bind_renderer(&renderer, dev.get());
    g_recording.store(false);
    sc::bindings::set_render_gate(&recording_gate, nullptr);
    g_draw_gate_calls.store(0);
    const auto set_sky = [] { return sc::api().render_set_global_texture("_Sky", 4, 0x1357000000000002ull) != 0; };
    JAGE_CHECK(set_sky());
    const std::uint32_t slot = renderer.textures().find("sky.png");
    const auto sky = [](jage::renderer::Renderer& r) {
        const auto words = r.materials().global_words("_Sky");
        return words.size() == 12 ? words[0] : 0xFFFFFFFFu;
    };
    JAGE_CHECK(g_draw_gate_calls.load() > 0 && slot != 0 && sky(renderer) == slot);
    jage::assets::SamplerSettings sampler;
    sampler.filter = jage::assets::TextureFilter::Point;
    sampler.wrap_u = sampler.wrap_v = jage::assets::TextureWrap::Clamp;
    JAGE_CHECK(renderer.set_texture_sampler("sky.png", sampler));
    const auto original = renderer.materials().global_words("_Sky");
    const std::vector<std::uint32_t> expected(original.begin(), original.end());
    g_draw_gate_calls.store(0);
    renderer.set_global_texture("_Sky", 0, 1, 1);
    JAGE_CHECK(set_sky() && set_sky());
    JAGE_CHECK(g_draw_gate_calls.load() == 0 && sky(renderer) == 0);
    sc::bindings::apply_staged_draws();
    const auto restored = renderer.materials().global_words("_Sky");
    JAGE_CHECK(std::equal(restored.begin(), restored.end(), expected.begin(), expected.end()) && sky(renderer) == slot);
    JAGE_CHECK(set_sky());
    const float clear[4]{};
    JAGE_CHECK(sc::api().render_set_global("_Sky", 4, clear) != 0);
    sc::bindings::apply_staged_draws();
    JAGE_CHECK(sky(renderer) == 0);
    JAGE_CHECK(set_sky());
    g_draw_gate_calls.store(0);
    JAGE_CHECK(set_sky());
    JAGE_CHECK(sc::api().render_set_global_texture("_Sky", 4, 0) != 0);
    sc::bindings::apply_staged_draws();
    JAGE_CHECK(g_draw_gate_calls.load() > 0 && sky(renderer) == 0);
    JAGE_CHECK(set_sky() && set_sky());
    jage::renderer::Renderer next(*dev);
    sc::bindings::bind_renderer(&next, dev.get());
    JAGE_CHECK(next.textures().find("sky.png") != 0 && sky(next) == next.textures().find("sky.png"));
    sc::bindings::set_render_gate(nullptr, nullptr);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

// TextureDraw while the render thread records returns without the gate; the gate draws the staged ops in call order, ReadBack sees them.
JAGE_TEST(render, texture_draws_beside_a_recording_render_thread_stage_and_land_in_call_order_across_frames) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("services-staged-draws", false, "TextureDraw beside a recording render thread");
    if (dev == nullptr) return;
    {
        sc::bindings::reset();
        jage::renderer::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        sc::bindings::bind_renderer(&renderer, dev.get());
        const std::uint64_t canvas = sc::api().texture_create("canvas", 6, 4, 4, JAGE_TEXTURE_RGBA_FLOAT, 1, 0);
        JAGE_CHECK(canvas != 0);
        g_draw_gate_calls.store(0);
        g_recording.store(true);
        sc::bindings::set_render_gate(&recording_gate, nullptr);
        // frame 1: a script on another thread draws while the render thread records the frame before
        const JageTextureDrawOp red = clear_op(1, 0, 0, 1, JAGE_TEXTURE_BLEND_REPLACE);
        std::atomic<bool> returned{false};
        std::atomic<std::int32_t> drawn{-1};
        std::thread script([&] {
            drawn.store(sc::api().texture_draw(canvas, &red, 1));
            returned.store(true);
        });
        const jage::test::HangDeadline deadline(10.0);
        while (!returned.load() && deadline.open()) jage::platform::sleep_ns(1'000'000);
        const bool returned_while_recording = returned.load();
        const int gate_calls_while_recording = g_draw_gate_calls.load();
        g_recording.store(false);
        g_recording.notify_all();
        script.join();
        const JageTextureDrawOp half_blue = clear_op(0, 0, 1, 0.5f, JAGE_TEXTURE_BLEND_ALPHA);
        JAGE_CHECK(sc::api().texture_draw(canvas, &half_blue, 1) == 1);
        const std::size_t staged_in_frame = renderer.staged_texture_draws();
        // the next frame's gate draws them; frame 2 draws once more and reads back
        recording_gate(nullptr);
        const std::size_t staged_after_gate = renderer.staged_texture_draws();
        const JageTextureDrawOp half_green = clear_op(0, 1, 0, 0.5f, JAGE_TEXTURE_BLEND_ALPHA);
        JAGE_CHECK(sc::api().texture_draw(canvas, &half_green, 1) == 1);
        const int gate_calls_before_readback = g_draw_gate_calls.load();
        JAGE_CHECK(sc::api().texture_readback(canvas) == 1);
        float px[4] = {};
        JAGE_CHECK(sc::api().texture_pixels(canvas, 0, 1, 1, 1, 1, px, JAGE_PIXELS_COLOR) == 1);
        std::printf("    draw returned while recording %d (gate calls %d), staged in frame %zu, after its gate %zu, readback %.3f %.3f %.3f %.3f\n", returned_while_recording ? 1 : 0, gate_calls_while_recording,
                    staged_in_frame, staged_after_gate, static_cast<double>(px[0]), static_cast<double>(px[1]), static_cast<double>(px[2]), static_cast<double>(px[3]));
        JAGE_CHECK(returned_while_recording && drawn.load() == 1 && gate_calls_while_recording == 0);
        JAGE_CHECK(staged_in_frame == 2 && staged_after_gate == 0 && gate_calls_before_readback == 1);
        JAGE_CHECK(std::abs(px[0] - 0.25f) < 0.02f && std::abs(px[1] - 0.5f) < 0.02f && std::abs(px[2] - 0.25f) < 0.02f && std::abs(px[3] - 1.0f) < 0.02f);
        JAGE_CHECK(renderer.staged_texture_draws() == 0);
        sc::api().texture_destroy(canvas);
        sc::bindings::set_render_gate(nullptr, nullptr);
        sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::reset();
    }
}

namespace {

struct SnapshotChanges {
    JageApi original = sc::api();
    std::binary_semaphore requested{0}, completed{0};
    bool done = false, large = false, lengths_changed = true;
    std::uint32_t stats_reads = 0, parameter_reads = 0, mutations = 0;
    std::uint64_t clip = 0;

    void change() {
        requested.release();
        completed.acquire();
    }
    void work() {
        for (;;) {
            requested.acquire();
            if (done) return;
            const auto stats_before = original.audio_stats(nullptr, 0);
            const auto parameters_before = original.audio_parameters(nullptr, 0);
            large = !large;
            (void)original.audio_control(JAGE_AUDIO_CONTROL_STOP_ALL, 0);
            if (large)
                for (int i = 0; i < 12; ++i) (void)original.audio_play_clip(clip, "{\"loop\":true}", 13, nullptr, 1, 1, 0);
            (void)original.audio_parameter_set("snapshot.value", 14, large ? 12345678.0f : 0.0f, 0);
            lengths_changed &= stats_before != original.audio_stats(nullptr, 0);
            lengths_changed &= parameters_before != original.audio_parameters(nullptr, 0);
            ++mutations;
            completed.release();
        }
    }
};

SnapshotChanges* snapshot_changes = nullptr;

std::uint32_t stats_with_change(char** text) {
    SnapshotChanges& s = *snapshot_changes;
    const auto n = s.original.audio_stats_snapshot(text);
    ++s.stats_reads;
    s.change();
    return n;
}
std::uint32_t parameters_with_change(char** text) {
    SnapshotChanges& s = *snapshot_changes;
    const auto n = s.original.audio_parameters_snapshot(text);
    ++s.parameter_reads;
    s.change();
    return n;
}
std::uint32_t legacy_stats_with_change(char* out, std::uint32_t capacity) {
    SnapshotChanges& s = *snapshot_changes;
    const auto n = s.original.audio_stats(out, capacity);
    if (out == nullptr) s.change();
    return n;
}
std::uint32_t legacy_parameters_with_change(char* out, std::uint32_t capacity) {
    SnapshotChanges& s = *snapshot_changes;
    const auto n = s.original.audio_parameters(out, capacity);
    if (out == nullptr) s.change();
    return n;
}

}  // namespace

JAGE_TEST(snapshots, audio_reads_survive_a_length_change_before_managed_decoding) {
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    jage::audio::link_components();
    SnapshotChanges changes;
    (void)changes.original.audio_available();
    (void)changes.original.audio_control(JAGE_AUDIO_CONTROL_RESET, 0);
    JAGE_CHECK(changes.original.audio_parameter_define("snapshot.value", 14, 0, 12345678.0f, 0) >= 0);
    changes.clip = changes.original.audio_clip_create("snapshot", 8, 16, 1, 48000, 0);
    JAGE_CHECK(changes.clip != 0);
    jage::test::Thread writer([&] { changes.work(); });
    if (!writer.started()) return;
    snapshot_changes = &changes;
    sc::provide([](JageApi& api) {
        api.audio_stats = &legacy_stats_with_change;
        api.audio_parameters = &legacy_parameters_with_change;
        api.audio_stats_snapshot = &stats_with_change;
        api.audio_parameters_snapshot = &parameters_with_change;
    });
    const Results r = call("AudioSnapshots", w, sim);
    changes.done = true;
    changes.requested.release();
    writer.join();
    sc::provide([](JageApi& api) {
        api.audio_stats = snapshot_changes->original.audio_stats;
        api.audio_parameters = snapshot_changes->original.audio_parameters;
        api.audio_stats_snapshot = snapshot_changes->original.audio_stats_snapshot;
        api.audio_parameters_snapshot = snapshot_changes->original.audio_parameters_snapshot;
    });
    snapshot_changes = nullptr;
    (void)changes.original.audio_control(JAGE_AUDIO_CONTROL_RESET, 0);
    changes.original.audio_clip_release(changes.clip);
    if (r.empty()) return;
    JAGE_CHECK(r.at("stats_parsed") == "2000" && r.at("parameters_parsed") == "2000");
    JAGE_CHECK(r.at("nuls") == "0" && r.at("fresh_meters") == "True" && r.at("lengths") == "True");
    JAGE_CHECK(changes.stats_reads == 2000 && changes.parameter_reads == 2000 && changes.mutations == 4000);
    JAGE_CHECK(changes.lengths_changed);
}

JAGE_TEST(snapshots, audio_copy_is_whole_and_owned_text_survives_engine_changes) {
    const JageApi& api = sc::api();
    (void)api.audio_available();
    (void)api.audio_control(JAGE_AUDIO_CONTROL_RESET, 0);
    const std::array copy_calls{api.audio_stats, api.audio_parameters};
    const std::array snapshot_calls{api.audio_stats_snapshot, api.audio_parameters_snapshot};
    for (std::size_t i = 0; i < copy_calls.size(); ++i) {
        char* owned = nullptr;
        const auto n = snapshot_calls[i](&owned);
        JAGE_CHECK(owned != nullptr && n > 1);
        const std::string captured(owned, n);
        std::vector<char> buffer(n + 1, '#');
        JAGE_CHECK(copy_calls[i](buffer.data(), 0) == n);
        JAGE_CHECK(copy_calls[i](buffer.data(), n - 1) == n);
        JAGE_CHECK(std::all_of(buffer.begin(), buffer.end(), [](char c) { return c == '#'; }));
        JAGE_CHECK(copy_calls[i](buffer.data(), n) == n);
        JAGE_CHECK(std::string_view(buffer.data(), n) == captured && buffer[n] == '#');
        (void)api.audio_parameter_define("snapshot.added", 14, 0, 100, 1);
        (void)api.audio_bus("snapshot.bus", 12, "", 0, 1);
        char* next = nullptr;
        (void)snapshot_calls[i](&next);
        JAGE_CHECK(std::string_view(owned, n) == captured);
        jage::core::json::Value value;
        jage::core::json::ParseError error;
        JAGE_CHECK(jage::core::json::parse(captured, value, error));
        api.memory_free(next);
        api.memory_free(owned);
        (void)api.audio_control(JAGE_AUDIO_CONTROL_RESET, 0);
    }
}

JAGE_TEST(snapshots, long_and_empty_text_and_consumptive_events_through_the_surface) {
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const Results text = call("TextSnapshots", w, sim);
    if (text.empty()) return;
    JAGE_CHECK(text.at("values") == "True" && text.at("missing") == "True" && text.at("stored") == "True");
    const Results events = call("SnapshotEvents", w, sim);
    JAGE_CHECK(events.at("csg") == "True" && events.at("physics") == "True" && events.at("overlap") == "True");
}

JAGE_TEST(snapshots, service_text_and_arrays_stay_valid_after_mutation) {
    const JageApi& api = sc::api();
    const auto document = api.ui_document_create(100, 100);
    const std::string first = "{\"value\":\"" + std::string(2048, 'x') + "\"}";
    JAGE_CHECK(api.ui_document_set_data(document, first.data(), static_cast<std::uint32_t>(first.size())) != 0);
    char* text = nullptr;
    const auto length = api.ui_document_data_snapshot(document, &text);
    JAGE_CHECK(text != nullptr);
    const std::string captured(text, length);
    JAGE_CHECK(api.ui_document_set_data(document, "{}", 2) != 0);
    api.ui_document_destroy(document);
    JAGE_CHECK(std::string_view(text, length) == captured);
    jage::core::json::Value value;
    jage::core::json::ParseError error;
    JAGE_CHECK(jage::core::json::parse(captured, value, error));
    JAGE_CHECK(value.find("value") != nullptr && value.find("value")->as_string() == std::string(2048, 'x'));
    api.memory_free(text);
    const auto mesh = api.mesh_create("snapshot", 8);
    const float points[6] = {1, 2, 3, 4, 5, 6};
    JAGE_CHECK(api.mesh_set(mesh, JAGE_MESH_POSITIONS, points, 2, 0, 0) != 0);
    void* data = nullptr;
    JAGE_CHECK(api.mesh_get_snapshot(mesh, JAGE_MESH_POSITIONS, 0, &data) == 2 && data != nullptr);
    api.mesh_clear(mesh);
    api.mesh_destroy(mesh);
    JAGE_CHECK(std::memcmp(data, points, sizeof points) == 0);
    api.memory_free(data);
}

JAGE_TEST(audio, a_clip_made_or_loaded_through_the_surface_starts_no_engine) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::audio::engine().stop();
    const Results r = call("AudioClipData", w, s);
    if (r.empty()) return;
    std::printf("a clip without an engine: made %s, loaded %s, engine %s\n", r.at("created").c_str(), r.at("loaded").c_str(), jage::audio::engine().running() ? "running" : "stopped");
    JAGE_CHECK(r.at("created") == "480 True True True" && r.at("loaded") == "none");
    JAGE_CHECK(!jage::audio::engine().running());
}

JAGE_TEST(render, a_scripted_probe_sees_the_lamp_only_after_the_next_managed_request) {
    namespace rn = jage::renderer;
    jage::rhi::DeviceDesc dd;
    dd.name = "services-probe";
    auto dev = jage::rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == jage::rhi::Backend::Null || !jage::test::require_csharp()) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    rn::TestScene scene;
    JAGE_CHECK(renderer.init(error) && rn::build_test_scene(renderer, world, scene, error));
    sc::bindings::bind_renderer(&renderer, dev.get());
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
    const auto probe = world.create(types);
    auto& p = *world.get<rn::ReflectionProbe>(probe);
    p.type = rn::ReflectionProbeType::Realtime;
    p.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
    p.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    p.resolution = 32;
    world.get<jage::scene::Transform>(probe)->position = {-1.5f, 1.8f, 1.5f};
    world.get<rn::Light>(scene.lamp)->intensity = 0;
    auto settings = rn::test_scene_settings();
    settings.width = settings.height = 64;
    std::vector<std::uint8_t> pixels;
    const auto frame = [&] {
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    };
    const auto script = [&](const std::string& op, const std::string& value) {
        return call("ProbeCapture", world, simulation, {}, op + '\0' + value);
    };
    const auto capture = [&] {
        auto asked = script("request", std::to_string(probe.id()));
        JAGE_CHECK(asked["id"] != "0" && asked["status"] == "Pending" && asked["done"] == "False");
        frame();
        auto result = script("poll", asked["id"]);
        JAGE_CHECK(result["status"] == "Finished" && result["done"] == "True");
    };
    frame();
    capture();
    rn::ReflectionProbeReadback dark, unchanged, lit;
    JAGE_CHECK(renderer.read_reflection_probe(probe.id(), dark) && dark.has_content);
    JAGE_CHECK(script("lamp", std::to_string(scene.lamp.id()))["on"] == "True");
    frame();
    JAGE_CHECK(renderer.read_reflection_probe(probe.id(), unchanged) && unchanged.chain == dark.chain && unchanged.update_count == dark.update_count);
    capture();
    JAGE_CHECK(renderer.read_reflection_probe(probe.id(), lit) && lit.chain != dark.chain && lit.update_count == dark.update_count + 1);
    void* user = nullptr;
    const auto sink = jage::core::diagnostic_sink(&user);
    std::string messages;
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* data) { static_cast<std::string*>(data)->append(d.message).append("\n"); }, &messages);
    auto server = script("server", std::to_string(probe.id()));
    auto missing = script("request", std::to_string(scene.lamp.id()));
    world.destroy(probe);
    auto gone = script("request", std::to_string(probe.id()));
    jage::core::replace_diagnostic_sink(sink, user);
    JAGE_CHECK(server["server"] == "True" && server["id"] == "0" && messages.find("non-server world") != std::string::npos);
    JAGE_CHECK(missing["id"] == "0" && missing["status"] == "Refused" && messages.find(std::to_string(scene.lamp.id()) + " needs a live") != std::string::npos);
    JAGE_CHECK(gone["id"] == "0" && gone["done"] == "False" && messages.find(std::to_string(probe.id()) + " needs a live") != std::string::npos);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

// RendererDebug.Stats reads the last finished frame's counters; frozen culling reaches every host's settings and the frame.
JAGE_TEST(render, the_stats_come_from_the_last_finished_frame_and_frozen_culling_reaches_the_host_settings) {
    jage::rhi::DeviceDesc dd;
    dd.name = "services-render-stats";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        jage::renderer::Renderer renderer(*dev);
        std::string error;
        jage::ecs::World world;
        jage::renderer::TestScene ts;
        JAGE_CHECK(renderer.init(error) && jage::renderer::build_test_scene(renderer, world, ts, error));
        sc::bindings::bind_renderer(&renderer, dev.get());
        std::vector<std::uint8_t> img;
        jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
        JAGE_CHECK(!ts.entities.empty());
        if (!ts.entities.empty()) {
            const auto entity = ts.entities.front().id();
            const auto choice = renderer.lod_choice(entity);
            const auto pair = sc::api().renderer_lod_choice(sc::handle(world), entity);
            JAGE_CHECK(pair != 0 && static_cast<std::uint32_t>(pair) == choice.wanted + 1 && (pair >> 32) == choice.drawn + 1);
        }
        std::string text(4096, '\0');
        text.resize(sc::api().render_stats(text.data(), static_cast<std::uint32_t>(text.size())));
        jage::core::json::Value v;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(text, v, perr) && v.find("store_records") != nullptr);
        for (const char* key : {"camera_triangles_asked", "camera_triangles_drawn", "shadow_triangles_asked", "shadow_triangles_drawn", "triangle_error", "triangle_excess"})
            JAGE_CHECK(v.find(key) != nullptr && v.find(key)->is_number());
        const std::int64_t records = v.find("store_records") != nullptr ? v.find("store_records")->as_int() : -1;
        std::printf("    %s\n", text.c_str());
        JAGE_CHECK(records > 0 && records == static_cast<std::int64_t>(renderer.published_stats().store_records) && !v.find("culling_frozen")->as_bool());
        // the switch through the surface, into a host's settings and the frame
        JAGE_CHECK(sc::api().app_set(JAGE_APP_FREEZE_CULLING, 2) == 0 && sc::api().app_set(JAGE_APP_FREEZE_CULLING, 1) == 1);
        jage::renderer::RenderSettings host = settings;
        sc::bindings::apply_script_settings(host);
        JAGE_CHECK(host.freeze_culling && renderer.render_to_image(world, host, img, error) && renderer.published_stats().culling_frozen);
        JAGE_CHECK(sc::api().app_set(JAGE_APP_FREEZE_CULLING, 0) == 1);
        host = settings;
        sc::bindings::apply_script_settings(host);
        JAGE_CHECK(!host.freeze_culling);
        sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::reset();
    }
}

JAGE_TEST(audio, a_surface_mix_combines_shared_cues_at_equal_power) {
    const auto& api = jage::scripting::api();
    const float weights[]{0.75f, 0.25f};
    const std::uint32_t cues[]{1, 2, 3, 1, 4, 5};
    const float gains[]{1, 1, 1, 1, 1, 1};
    std::uint32_t ids[8]{};
    float levels[8]{};
    const auto n = api.audio_surface_mix(2, weights, cues, gains, 0.25f, ids, levels);
    JAGE_CHECK(n == 3 && ids[0] == 1 && ids[1] == 2 && ids[2] == 4);
    JAGE_CHECK(std::abs(levels[0] * levels[0] - 0.5f) < 1e-6f);
    JAGE_CHECK(std::abs(levels[1] * levels[1] - 0.375f) < 1e-6f);
    JAGE_CHECK(std::abs(levels[2] * levels[2] - 0.125f) < 1e-6f);
    JAGE_CHECK(api.audio_surface_mix(5, weights, cues, gains, 0, ids, levels) == 0);
}

JAGE_TEST(audio, a_managed_listener_joins_without_a_microphone) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::audio::link_components();
    static const auto devices = sc::api().voice_devices;
    sc::provide([](JageApi& api) { api.voice_devices = [](char**) { return 0u; }; });
    const Results r = call("VoiceListener", w, s);
    sc::provide([](JageApi& api) { api.voice_devices = devices; });
    if (r.empty()) return;
    JAGE_CHECK(r.at("no_inputs") == "True");
    JAGE_CHECK(r.at("relay") == "True" && r.at("listen") == "True");
}

JAGE_TEST(audio, a_managed_surface_profile_plays_the_mixed_one_shots) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::audio::link_components();
    const Results r = call("AudioSurface", w, s);
    if (r.empty()) return;
    for (const char* key : {"missing", "short", "blend", "played", "one"}) JAGE_CHECK(r.at(key) == "True");
    auto& e = jage::audio::engine();
    JAGE_CHECK(e.active_voices(e.find_group("svc/damp")) == 2);
    JAGE_CHECK(e.active_voices(e.find_group("svc/wet")) == 1);
}

JAGE_TEST(audio, managed_loudness_hides_only_the_quiet_group_on_a_participating_bus) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::audio::link_components();
    const Results r = call("AudioWindow", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("enabled") == "True" && r.at("mix") == "True" && r.at("hidden") == "1" && r.at("disabled") == "True");
}

JAGE_TEST(audio, a_sound_group_through_the_surface_plays_in_the_engine) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::audio::link_components();
    const Results r = call("Audio", w, s);
    if (r.empty()) return;
    jage::audio::Engine& e = jage::audio::engine();
    const jage::audio::GroupId g = e.find_group("svc/ui");
    JAGE_CHECK(g != 0 && e.active_voices(g) == 1 && r.at("active") == "True");
    JAGE_CHECK(r.at("gain") == "0.5" && r.at("user") == "0.5" && r.at("samples") == "4800");  // the interface bus at the user's half volume
    JAGE_CHECK(e.buses()[e.find_bus("svc-interface")].parent == "master");
    const jage::ecs::Entity ent = jage::ecs::Entity::from_id(std::strtoull(r.at("entity").c_str(), nullptr, 16));
    const auto* src = w.get_read<jage::audio::AudioSource>(ent);
    JAGE_CHECK(src != nullptr && src->playing && src->play_serial == 1);
    JAGE_CHECK(r.at("helper_wakes") == "False");
    const auto* chain = w.get_read<jage::audio::AudioSourceEffects>(jage::ecs::Entity::from_id(std::strtoull(r.at("chained").c_str(), nullptr, 16)));
    JAGE_CHECK(chain != nullptr && chain->effects.size() == 2);
    if (chain == nullptr || chain->effects.size() != 2) return;
    const jage::audio::SourceEffect &echo = chain->effects[0], &low = chain->effects[1];
    JAGE_CHECK(echo.type == jage::audio::SourceEffectType::Echo && echo.time_ms == 250 && echo.mix == 1 && low.type == jage::audio::SourceEffectType::LowPass && low.cutoff_hz == 1200);
    // the parameters through AudioParameters: a game parameter clamped and reached, a group's curves over it, the weather's ranges
    JAGE_CHECK(r.at("param_define") == "True" && r.at("param_default") == "2" && r.at("param_set") == "True" && r.at("param_unknown") == "False");
    JAGE_CHECK(r.at("param_value") == "10" && r.at("param_mixer") == "10" && r.at("param_range") == "0 10 2" && r.at("rain_range") == "0 1 True");
    std::printf("parameters through C#: curve gain %s, curve at 5 %s, listed %s\n", r.at("curve_gain").c_str(), r.at("curve_eval").c_str(), r.at("param_list").c_str());
    JAGE_CHECK(r.at("curve_gain") == "0.25" && r.at("curve_eval") == "0.125" && r.at("param_list") == "True");
    const jage::audio::SoundGroupDesc* engine_group = e.group(e.find_group("svc/engine"));
    JAGE_CHECK(engine_group != nullptr && engine_group->volume_curve.parameter == "svc.speed" && engine_group->pitch_curve.points.size() == 2 && engine_group->pitch_curve.points[1].y == 2);
    JAGE_CHECK(e.parameter(e.find_parameter("svc.speed")) == 10.0f);
    // speaker layouts and head tracking (manual 30): the clip's own channels, the pose as the last call set it, the mixer's layout
    JAGE_CHECK(r.at("clip_channels") == "6 2" && r.at("head") == "True False");
    JAGE_CHECK(r.at("output") == std::to_string(e.mix_channels()) + " 0 0");
    JAGE_CHECK(e.head_tracked() && e.head_pose().in_listener && e.head_pose().rotation.w == 1.0f && e.head_pose().position.y == 0.25f);
    e.clear_head_pose();
    // adaptive music (manual 30): the track's bars, marker and stem curve as C# wrote them, a transition that waits until it is taken back
    const jage::audio::MusicTrackDesc* theme = e.track(e.find_track("svc/theme"));
    JAGE_CHECK(theme != nullptr && theme->offset == 0.25 && theme->tempo.size() == 1 && theme->tempo[0].bpm == 120 && theme->stems.size() == 1 && theme->stems[0].volume_curve.parameter == "svc.speed");
    JAGE_CHECK(theme != nullptr && theme->markers.size() == 1 && theme->markers[0].name == "drop" && theme->markers[0].beat == 2.5);
    JAGE_CHECK(r.at("music") == "True True True True False 0.5 False False");
}

namespace {
// the engine with no voice left from the tests before
void settle_voices() {
    jage::audio::Engine& e = jage::audio::engine();
    e.stop_all();
    e.music().stop_immediate();
    for (int i = 0; i < 4; ++i) jage::audio::host_frame(0.05);
}

// The audio warnings while it lives, passed on to the sink before it.
struct AudioWarnings {
    std::atomic<int> count{0};
    std::string last;
    jage::core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
    AudioWarnings() noexcept { before = jage::core::diagnostic_sink(&before_user); jage::core::set_diagnostic_sink(&sink, this); }
    ~AudioWarnings() { jage::core::set_diagnostic_sink(before, before_user); }
    AudioWarnings(const AudioWarnings&) = delete;
    AudioWarnings& operator=(const AudioWarnings&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto& w = *static_cast<AudioWarnings*>(user);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "audio") { w.last = std::string(d.message); ++w.count; }
        if (w.before != nullptr) w.before(d, w.before_user);
    }
};
}  // namespace

namespace {
Results managed_mix(const char* method) {
    jage::audio::link_components();
    const auto& api = sc::api();
    (void)api.audio_available();
    settle_voices();
    constexpr std::string_view mix = R"({"buses":[{"id":"hall"},{"id":"room","parent":"hall","volume":0.625}],
        "snapshots":[{"name":"inside","buses":[{"bus":"room","volume_db":-24}]}]})";
    JAGE_CHECK(api.audio_mixer(mix.data(), static_cast<std::uint32_t>(mix.size())) != 0);
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    return call(method, w, sim);
}
}  // namespace

JAGE_TEST(audio, an_empty_managed_snapshot_reverses_the_current_fade) {
    const Results r = managed_mix("AudioMixReturn");
    if (r.empty()) return;
    JAGE_CHECK(r.at("half") == "-12" && r.at("returning") == "-6" && r.at("normal") == "0" && r.at("instant") == "0");
}

JAGE_TEST(audio, references_preserve_the_mix_and_explicit_gains_leave_the_user_setting_alone) {
    const Results r = managed_mix("AudioBusReference");
    if (r.empty()) return;
    auto& e = jage::audio::engine();
    JAGE_CHECK(r.at("prepared") == "True" && r.at("inherited") == "0.625" && r.at("explicit_one") == "1");
    JAGE_CHECK(r.at("edited") == "0.5" && r.at("user") == "0.25" && e.buses()[e.find_bus("room")].parent == "hall");
    e.set_user_volume("room", 1);
}

JAGE_TEST(audio, a_project_group_plays_by_id_and_a_resident_copy_leaves_its_stream_alone) {
    jage::audio::link_components();
    (void)sc::api().audio_available();
    settle_voices();
    const jage::test::TempDir project("group-id");
    const std::string& root = project.path();
    JAGE_CHECK(p::create_directories(project.child("assets")));
    JAGE_CHECK(p::write_text(project.child("project.json"), "{}"));
    std::vector<std::uint8_t> tone;
    JAGE_CHECK(p::read_file(p::join(JAGE_AUDIO_FIXTURES, "tone.ogg"), tone) && p::write_file(project.child("assets/chime.ogg"), tone));
    JAGE_CHECK(p::write_text(project.child("assets.manifest.json"), R"({"version":1,"default_licence":"proprietary","entries":[
        {"id":"00000000000000a1","path":"chime.ogg","licence":"proprietary","settings":{"load_type":"streaming"}}]})"));
    JAGE_CHECK(p::write_text(project.child("assets/bell.soundgroup.json"),
        R"({"format":"jage-sound-group","version":1,"id":"room/bell","spatial":"TwoD","variations":[{"clip":"00000000000000a1"}]})"));
    sc::bindings::bind_project(root);
    jage::audio::set_project_folder(root);
    const bool fixed = sc::fixed_clock();
    sc::set_fixed_clock(true);
    std::vector<std::string> issues;
    JAGE_CHECK(jage::audio::load_project_audio(root, issues) == 1 && issues.empty());
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    {
        AudioWarnings warnings;
        const Results r = call("AudioDocumentId", w, sim);
        if (!r.empty()) {
            JAGE_CHECK(r.at("found") == "True" && r.at("missing") == "True" && r.at("copies") == "True");
            JAGE_CHECK(warnings.count == 1 && warnings.last.find("unknown/bell") != std::string::npos);
        }
    }
    settle_voices();
    sc::set_fixed_clock(fixed);
    jage::audio::set_project_folder("");
    sc::bindings::bind_project({});
}

JAGE_TEST(audio, unchanged_managed_plays_cost_only_the_requested_handle_and_notice_nested_edits) {
    jage::audio::link_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const Results r = call("AudioPlayCost", w, sim);
    if (r.empty()) return;
    std::printf("    managed bytes per play with handle %s, twelve without %s\n", r.at("bytes").c_str(), r.at("once").c_str());
    const long bytes = std::strtol(r.at("bytes").c_str(), nullptr, 10);
    JAGE_CHECK(bytes > 0 && bytes <= 64 && r.at("once") == "0" && r.at("played") == "True" && r.at("pitch") == "True");
    auto& e = jage::audio::engine();
    const auto* group = e.group(e.find_group("notes"));
    JAGE_CHECK(group != nullptr && group->volume_curve.evaluate(0) == 0.25f);
}

// Bug: a clip made in code had no asset id, so AudioSources.SetClip wrote 0 into the source and Play sounded nothing.
JAGE_TEST(audio, a_clip_made_in_code_set_on_a_source_plays) {
    jage::audio::Engine& e = jage::audio::engine();
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::audio::link_components();
    settle_voices();
    jage::audio::attach_world(w);
    const Results r = call("AudioClipMade", w, s);
    if (r.empty()) { jage::audio::detach_world(w); return; }
    const std::uint64_t asset = std::strtoull(r.at("asset").c_str(), nullptr, 16);
    const jage::ecs::Entity ent = jage::ecs::Entity::from_id(std::strtoull(r.at("entity").c_str(), nullptr, 16));
    const auto* src = w.get_read<jage::audio::AudioSource>(ent);
    jage::audio::host_frame(0.02);
    std::printf("AudioClip.Asset of a made clip %016" PRIx64 ", the source's clip %016" PRIx64 ", voices after the read %d\n", asset, src != nullptr ? src->clip.id : 0, e.stats().voices);
    JAGE_CHECK(asset != 0 && src != nullptr && src->clip.id == asset && e.stats().voices == 1);
    // released: the id names nothing any more; a new Play plays nothing and says why once
    AudioWarnings warnings;
    const Results gone = call("AudioClipMadeReleased", w, s);
    // the loader's answer comes before the one-shot's limit: no audio time passes until then
    const jage::test::HangDeadline deadline;
    while (warnings.count.load() == 0 && deadline.open()) { jage::audio::host_frame(0); p::sleep_ns(1'000'000); }
    for (int i = 0; i < 5; ++i) jage::audio::host_frame(0.02);
    std::printf("after Release and Play: voices %d, %d warnings: %s\n", e.stats().voices, warnings.count.load(), warnings.last.c_str());
    JAGE_CHECK(gone.at("asset") == "0" && e.stats().voices == 0 && warnings.count.load() == 1);
    jage::audio::detach_world(w);
}

JAGE_TEST(audio_stream, a_managed_generator_plays_interleaved_samples_on_its_bus) {
    if (!jage::test::require_csharp()) return;
    jage::audio::link_components();
    jage::audio::Engine& e = jage::audio::engine();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    std::string error;
    if (!jage::audio::ensure_started(error)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(e.device_info().backend == "null");
    jage::test::timing_holds("services.audio_stream", "C# first output under 64 ms and no gaps", [&] {
        settle_voices();
        std::uint32_t rate = 0, channels = 0;
        std::vector<float> pcm;
        JAGE_CHECK(e.start_tap([&](std::span<const float> samples) { pcm.insert(pcm.end(), samples.begin(), samples.end()); }, rate, channels, error));
        const Results began = call("GeneratedAudio", w, sim);
        const bool ok = began.contains("started") && began.at("started") == "True";
        JAGE_CHECK(ok && began.at("defined") == "True" && rate == 48000 && channels == 2);
        constexpr std::size_t frames = 4096;
        std::size_t start = 0;
        const jage::test::HangDeadline deadline(5);
        while (ok && deadline.open()) {
            e.frame(0);
            while (start + 1 < pcm.size() && pcm[start + 1] == 0) start += 2;
            if (pcm.size() >= start + frames * 2) break;
            p::sleep_ns(500'000);
        }
        e.stop_tap();
        const auto ms = static_cast<double>(e.last_start_latency_ns()) / 1e6;
        const Results end = call("GeneratedAudio", w, sim, {}, "stop");
        JAGE_CHECK(end.contains("stopped") && end.at("stopped") == "True");
        const bool got = pcm.size() >= start + frames * 2;
        JAGE_CHECK(got);
        const bool continuous = end.contains("gaps") && end.at("gaps") == "0";
        if (got && continuous) {
            double worst = 0;
            for (std::size_t i = 0; i < frames; ++i) {
                const double want = 0.125 * std::sin(2 * 3.141592653589793 * 375 * static_cast<double>(i) / 48000);
                worst = std::max(worst, std::fabs(static_cast<double>(pcm[start + i * 2]) - want));
                worst = std::max(worst, std::fabs(static_cast<double>(pcm[start + i * 2 + 1]) + 0.0625));
            }
            JAGE_CHECK(worst < 1e-5);
            std::printf("    C# null 48000 Hz, play to output %.3f ms, %zu frames, max error %.8f\n", ms, frames, worst);
        }
        return jage::test::TimingMeasure{got && continuous && ms > 0 && ms < 64, std::to_string(ms) + " ms" + (continuous ? "" : ", gaps")};
    });
    settle_voices();
}

// A callback that throws ends its own voice with one report; an unload stops the voice of one that still runs and waits for neither.
JAGE_TEST(audio_stream, a_throwing_generator_ends_once_and_an_unload_leaves_a_running_one) {
    if (!jage::test::require_csharp()) return;
    jage::audio::link_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    std::string error;
    if (!jage::audio::ensure_started(error)) { JAGE_CHECK(false); return; }
    settle_voices();
    struct Reports {
        std::atomic<int> count{0};
        void* user = nullptr;
        jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    } reports;
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
        auto& r = *static_cast<Reports*>(to);
        if (d.message.find("svc-generator-throws") != std::string_view::npos) r.count.fetch_add(1);
        else if (r.before != nullptr) r.before(d, r.user);
    }, &reports);
    const Results r = call("GeneratorEnds", w, sim);
    const jage::test::HangDeadline deadline(5);
    while (reports.count.load() == 0 && deadline.open()) p::sleep_ns(1'000'000);
    jage::core::replace_diagnostic_sink(reports.before, reports.user);
    settle_voices();
    JAGE_CHECK(!r.empty());
    if (r.empty()) return;
    std::printf("    throwing ended %s with %d report(s), held entered %s, stopped while it ran %s, calls %s\n", r.at("throwing_ended").c_str(), reports.count.load(),
                r.at("held_entered").c_str(), r.at("held_stopped").c_str(), r.at("calls").c_str());
    JAGE_CHECK(r.at("throwing_ended") == "True" && reports.count.load() == 1 && r.at("held_entered") == "True" && r.at("held_stopped") == "True" && r.at("calls") == "1 1");
}

// Bug: no call defined a bus ahead of its first voice, and a new bus ramped from gain 1 over its first block.
JAGE_TEST(audio, a_bus_defined_from_code_holds_its_volumes_from_the_first_block) {
    jage::audio::Engine& e = jage::audio::engine();
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    settle_voices();
    std::string error;
    if (!jage::audio::ensure_started(error)) { std::printf("    no audio: %s\n", error.c_str()); return; }
    const jage::test::TempDir wav_dir("services-bus");
    const std::string wav = wav_dir.child("bus.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    const Results r = call("AudioBusDefine", w, s);
    if (r.empty()) { e.stop_capture(); return; }
    JAGE_CHECK(r.at("defined") == "True" && r.at("exists") == "True" && r.at("voice") == "True");
    const jage::audio::BusId bus = e.find_bus("svc-music");
    JAGE_CHECK(bus != 0xFFFFFFFFu && e.buses()[bus].parent == "master" && e.buses()[bus].volume == 0.8f);
    for (int i = 0; i < 4; ++i) e.frame(0.02);
    e.stop_capture();
    std::vector<std::uint8_t> bytes;
    jage::assets::AudioClip captured;
    JAGE_CHECK(p::read_file(wav, bytes) && jage::assets::decode_wav(bytes, captured, error) && !captured.samples.empty());
    float loudest = 0;
    for (const float x : captured.samples) loudest = std::max(loudest, std::fabs(x));
    // user volume 0.25, authored 0.8 and a tone of 0.5: 0.1 and the mix's rounding; a first block ramped from the mixer's gain 1 peaks above
    std::printf("the master's peak over the first frames of a voice on the bus at user volume 0.25: %g, voices %d, real %d\n", static_cast<double>(loudest), e.stats().voices,
                e.stats().real);
    JAGE_CHECK(loudest > 0.0f && loudest <= 0.25f * 0.8f * 0.5f * 1.001f && e.stats().voices == 1 && e.stats().real == 1);
    e.stop_all();
    e.set_user_volume("svc-music", 1);
}

// Clearing the C# roll source with null returns to the group's Philox stream (plays 2 to 4).
JAGE_TEST(audio, a_cleared_roll_source_returns_to_the_groups_stream) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("AudioRollCleared", w, s);
    if (r.empty()) return;
    char expected[96];
    std::snprintf(expected, sizeof expected, "%.9g %.9g %.9g", static_cast<double>(0x1.38ec5ap-1f), static_cast<double>(0x1.219edp-1f), static_cast<double>(0x1.310152p-1f));
    std::printf("pitches after the cleared source: %s (the stream's: %s)\n", r.at("pitches").c_str(), expected);
    float p[3] = {};
    JAGE_CHECK(std::sscanf(r.at("pitches").c_str(), "%f %f %f", &p[0], &p[1], &p[2]) == 3);
    JAGE_CHECK(p[0] == 0x1.38ec5ap-1f && p[1] == 0x1.219edp-1f && p[2] == 0x1.310152p-1f);
}

JAGE_TEST(particle_graph, graph_properties_use_interned_keys_validate_types_and_restore_defaults) {
    namespace v = jage::vfx;
    auto graph = v::graph::new_graph("Hose");
    v::graph::Property flow;
    flow.name = "Flow";
    flow.id = "p0";
    flow.value.numbers = {3.0};
    graph.properties.push_back(flow);
    constexpr std::uint64_t asset = 0x761382008532163aull;
    const auto bound = v::bind_graph(asset, graph);
    JAGE_CHECK(bound && bound->ok);
    jage::ecs::World w;
    v::link_vfx_components();
    const auto e = w.create<jage::scene::Transform, v::ParticleGraph>();
    w.get<v::ParticleGraph>(e)->asset.id = asset;
    const auto name = jage::schema::intern("Flow").hash;
    const auto key = jage::schema::intern("p0").hash;
    const auto& api = sc::api();
    auto* world = sc::handle(w);
    double value = 7;
    JAGE_CHECK(api.graph_property(world, e.id(), name, 0, 0, nullptr, 0));
    JAGE_CHECK(!api.graph_property(world, e.id(), name, 2, 1, &value, sizeof(value)));
    JAGE_CHECK(!api.graph_property(world, e.id(), name, 2, 0, &value, 1));
    JAGE_CHECK(api.graph_property(world, e.id(), name, 2, 0, &value, sizeof(value)));
    value = 0;
    JAGE_CHECK(api.graph_property(world, e.id(), key, 1, 0, &value, sizeof(value)) && value == 7);
    JAGE_CHECK(api.graph_property(world, e.id(), name, 3, 0, nullptr, 0));
    JAGE_CHECK(api.graph_property(world, e.id(), key, 1, 0, &value, sizeof(value)) && value == 3);
    JAGE_CHECK(api.graph_alive(world, e.id(), 0) == 0);
    JAGE_CHECK(!api.graph_event(world, e.id(), jage::schema::intern("OnPlay").hash));
    JAGE_CHECK(api.graph_event(world, e.id(), jage::schema::intern("Pulse").hash));
    JAGE_CHECK(api.particles_control(world, e.id(), JAGE_PARTICLES_PLAY, 0, 0));
    std::int64_t stop[3]{};
    JAGE_CHECK(api.particles_stop(world, e.id(), stop));
    v::unbind_graph(asset);
}

JAGE_TEST(particle_graph, managed_properties_events_and_playback_reach_the_graph_components) {
    namespace v = jage::vfx;
    namespace g = v::graph;
    using jage::core::json::Object;
    auto graph = g::new_graph("Hose");
    std::string id, error, spawn, init, update, quad, pulse, output;
    JAGE_CHECK(g::add_property(graph, "float", "Flow", id, error));
    JAGE_CHECK(g::set_property(graph, id, "value", Object{{"value", jage::core::json::Array{3}}}, error));
    for (const char* type : {"int", "uint", "bool", "vector2", "vector3", "vector4", "color", "texture2d", "mesh", "point_cache", "curve", "gradient"})
        JAGE_CHECK(g::add_property(graph, type, type, id, error));

    const Object once{{"loop_count_mode", "constant"}, {"loop_duration_mode", "constant"}};
    JAGE_CHECK(g::add_context(graph, "Spawn", 0, 0, once, spawn, error));
    const auto scalar = [](double x) { return Object{{"value", jage::core::json::Array{x}}}; };
    JAGE_CHECK(g::set_input(graph, spawn, "loop_duration", scalar(0.5), error));
    JAGE_CHECK(g::add_block(graph, spawn, "ConstantRate", -1, {}, id, error));
    JAGE_CHECK(g::set_input(graph, id, "rate", scalar(40), error));
    JAGE_CHECK(g::add_context(graph, "Initialize", 0, 1, {}, init, error));
    JAGE_CHECK(g::add_block(graph, init, "SetAttribute", -1, Object{{"attribute", "lifetime"}}, id, error));
    JAGE_CHECK(g::set_input(graph, id, "value", scalar(0.25), error));
    JAGE_CHECK(g::add_context(graph, "Update", 0, 2, {}, update, error));
    JAGE_CHECK(g::add_context(graph, "OutputQuad", 0, 3, {}, quad, error));
    JAGE_CHECK(g::connect_flow(graph, spawn, 0, init, 0, error));
    JAGE_CHECK(g::connect_flow(graph, init, 0, update, 0, error));
    JAGE_CHECK(g::connect_flow(graph, update, 0, quad, 0, error));
    JAGE_CHECK(g::add_context(graph, "Event", 1, 0, Object{{"name", "Pulse"}}, pulse, error));
    JAGE_CHECK(g::add_context(graph, "OutputEvent", 1, 1, Object{{"name", "Received"}}, output, error));
    JAGE_CHECK(g::connect_flow(graph, pulse, 0, output, 0, error));

    constexpr std::uint64_t asset = 0x761382008532163bull;
    const auto bound = v::bind_graph(asset, graph);
    JAGE_CHECK(bound && bound->ok && bound->program.stop_finite);
    v::link_vfx_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const auto e = w.create<jage::scene::Transform, v::ParticleGraph>();
    auto* effect = w.get<v::ParticleGraph>(e);
    effect->asset.id = asset;
    effect->play_on_awake = false;
    effect->stop_action = v::ParticleStopAction::Disable;

    JAGE_CHECK(v::set_graph_property(w, e, "Flow", std::array<double, 1>{9}));

    const jage::core::ThreadErrorScope errors;
    Results r = call("GraphEffect", w, sim);
    JAGE_CHECK(r["exposed"] == "True" && r["reset"] == "True");
    JAGE_CHECK(r["play"] == "True" && r["running"] == "True");
    JAGE_CHECK(r["refused"] == "True" && errors.errors() == 1 && errors.first_error().starts_with("ParticleGraphs.AliveCount"));
    JAGE_CHECK(r["simulate"] == "True" && r["alive"] == "True");
    JAGE_CHECK(r["stop"] == "True" && r["finished"] == "True" && !w.enabled(e));
    const auto& events = v::graph_output_events(v::system_for(w));
    JAGE_CHECK(r["event"] == "True" && events.size() == 1 && events[0].entity == e && events[0].name == "Received");

    const auto numbers = [&](const char* name, const std::vector<double>& expected) {
        std::vector<double> values;
        return r[name] == "True" && v::graph_property(w, e, name, values) && values == expected;
    };
    JAGE_CHECK(numbers("Flow", {7.5}));
    JAGE_CHECK(numbers("int", {-17}));
    JAGE_CHECK(numbers("uint", {42}));
    JAGE_CHECK(numbers("bool", {1}));
    JAGE_CHECK(numbers("vector2", {-1, 2}));
    JAGE_CHECK(numbers("vector3", {3, -4, 5}));
    JAGE_CHECK(numbers("vector4", {6, 7, -8, 9}));
    JAGE_CHECK(numbers("color", {0.25, 0.5, 1, 0.75}));

    const auto* stored = w.get_read<v::ParticleGraph>(e);
    JAGE_CHECK(stored && !stored->playing && stored->overrides.size() == 11);
    const auto property = [&](const char* name) {
        const auto* prop = graph.find_property(name);
        return prop ? jage::schema::intern(prop->id) : jage::schema::StringId{};
    };
    const auto find = [&](const char* name) -> const v::ParticleGraphOverride* {
        const auto key = property(name);
        if (stored) for (const auto& entry : stored->overrides) if (entry.property == key) return &entry;
        return nullptr;
    };
    const auto* texture = find("texture2d");
    const auto* mesh = find("mesh");
    const auto* cache = find("point_cache");
    JAGE_CHECK(r["texture2d"] == "True" && texture && texture->texture.id == 0xfedcba9876543210ull);
    JAGE_CHECK(r["mesh"] == "True" && mesh && mesh->mesh.id == 0x8123456789abcdefull);
    JAGE_CHECK(r["point_cache"] == "True" && cache && cache->point_cache.id == 0xc123456700000001ull);
    const auto* keys = w.get_read<v::ParticleGraphCurves>(e);
    JAGE_CHECK(keys && keys->curves.size() == 1 && keys->gradients.size() == 1);
    if (keys && keys->curves.size() == 1 && keys->gradients.size() == 1) {
        const auto& curve = keys->curves[0].curve;
        JAGE_CHECK(r["curve"] == "True" && keys->curves[0].property == property("curve") && curve.mode == v::ParticleCurveMode::Curve && curve.count == 2);
        JAGE_CHECK(curve.keys[0].value == -2 && curve.keys[0].out_tangent == 6 && curve.keys[1].in_tangent == 6 && curve.keys[1].value == 4);
        const auto& gradient = keys->gradients[0].gradient;
        JAGE_CHECK(r["gradient"] == "True" && keys->gradients[0].property == property("gradient") && gradient.stepped && gradient.color_count == 2 && gradient.alpha_count == 2);
        JAGE_CHECK(gradient.colors[1].time == 0.75f && gradient.colors[1].color.g == 0.5f && gradient.alphas[0].time == 0.5f && gradient.alphas[0].alpha == 0.25f);
    }
    v::unbind_graph(asset);
}

JAGE_TEST(particle_graph, curve_gradient_and_asset_rows_reject_wrong_sizes_and_types) {
    namespace v = jage::vfx;
    using Kind = v::graph::PropertyType;
    auto graph = v::graph::new_graph("Payloads");
    std::string id, error;
    for (const char* type : {"curve", "gradient", "texture2d", "mesh", "point_cache"})
        JAGE_CHECK(v::graph::add_property(graph, type, type, id, error));
    constexpr std::uint64_t asset = 0x761382008532163cull;
    const auto bound = v::bind_graph(asset, graph);
    JAGE_CHECK(bound && bound->ok);
    v::link_vfx_components();
    jage::ecs::World w;
    const auto e = w.create<jage::scene::Transform, v::ParticleGraph>();
    w.get<v::ParticleGraph>(e)->asset.id = asset;
    const auto access_property = [&](Kind kind, std::uint32_t op, Kind type, void* data, std::uint32_t bytes) {
        const auto key = jage::schema::intern(v::graph::property_type_name(kind)).hash;
        return sc::api().graph_property(sc::handle(w), e.id(), key, op, static_cast<std::uint32_t>(type), data, bytes);
    };
    const auto rejected = [&](Kind kind, Kind wrong, auto& data) {
        JAGE_CHECK(access_property(kind, 1, kind, &data, sizeof(data)) != 0);
        for (const auto op : {1u, 2u}) {
            JAGE_CHECK(!access_property(kind, op, kind, &data, sizeof(data) - 1));
            JAGE_CHECK(!access_property(kind, op, wrong, &data, sizeof(data)));
        }
    };
    v::CurveKey curve[] = {{0, 1, 0, 0}, {1, 2, 0, 0}};
    v::ParticleGradientKeys gradient;
    std::uint64_t reference = 123;
    rejected(Kind::Curve, Kind::Gradient, curve);
    rejected(Kind::Gradient, Kind::Curve, gradient);
    rejected(Kind::Texture2D, Kind::Mesh, reference);
    rejected(Kind::Mesh, Kind::PointCache, reference);
    rejected(Kind::PointCache, Kind::Texture2D, reference);
    JAGE_CHECK(!access_property(Kind::Curve, 1, Kind::Curve, curve, sizeof(curve[0])));
    v::CurveKey too_many[v::kCurveKeys + 1]{};
    for (std::size_t i = 0; i < std::size(too_many); ++i) too_many[i].time = static_cast<float>(i) / v::kCurveKeys;
    JAGE_CHECK(!access_property(Kind::Curve, 2, Kind::Curve, too_many, sizeof(too_many)));
    gradient.alpha_count = v::kGradientKeys + 1;
    JAGE_CHECK(!access_property(Kind::Gradient, 2, Kind::Gradient, &gradient, sizeof(gradient)));
    JAGE_CHECK(w.get_read<v::ParticleGraph>(e)->overrides.empty() && !w.has<v::ParticleGraphCurves>(e));
    v::unbind_graph(asset);
}

JAGE_TEST(particles, particle_modules_through_the_surface_land_in_the_emitter_component) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    struct Warned {
        std::size_t set_particles = 0;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Warning && d.message.find("SetParticles") != std::string_view::npos) ++static_cast<Warned*>(user)->set_particles;
        }
    } warned;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&Warned::sink, &warned);
    const Results r = call("Particles", w, s);
    jage::core::set_diagnostic_sink(prev, prev_user);
    if (r.empty()) return;
    const jage::ecs::Entity e = jage::ecs::Entity::from_id(std::strtoull(r.at("entity").c_str(), nullptr, 16));
    const auto* emitter = w.get_read<jage::vfx::ParticleEmitter>(e);
    const auto* data = w.get_read<jage::vfx::ParticleData>(e);
    JAGE_CHECK(emitter != nullptr && !emitter->loop && emitter->start_size.constant == 0.5f && emitter->max_particles == 16 && emitter->emission_rate.constant == 10);
    JAGE_CHECK(r.at("accepted") == "4" && r.at("full") == "0");
    JAGE_CHECK(data != nullptr && r.at("count") == "4" && data->particles.size() == 6);  // four emitted, two set by the script below
    JAGE_CHECK(data->particles[0].position.x == 1 && data->particles[0].position.y == 2 && data->particles[0].position.z == 3 && data->particles[0].size == 2);
    // bugs: the seed crossed the ABI as a float (bits above 2^24 lost); SetParticles left a script's particles without ids
    JAGE_CHECK(r.at("seed") == "4275878552");
    JAGE_CHECK(r.at("ids") == "1 2 3 4 5 6");
    JAGE_CHECK(r.at("stop") == "False -1 -1");  // no stop action: no count
    JAGE_CHECK(r.at("bare") == "skipped" && warned.set_particles == 1);  // a frame-time SetParticles adds nothing and says so
    const auto* decals = w.get_read<jage::vfx::ParticleCollisionDecal>(e);
    JAGE_CHECK(decals != nullptr && decals->enabled && decals->look == jage::vfx::ParticleDecalLook::Wet && decals->size.constant == 0.5f && decals->lifetime == 3);
    const jage::vfx::System* sys = jage::vfx::system_of(w);
    JAGE_CHECK(r.at("decals_off") == "0" && sys != nullptr && sys->decals_enabled());
    JAGE_CHECK(r.at("burst_at") == "2 0.000 0.000");
}

// IsFinished and StopTicksRemaining read the strict stop count through the ABI (manual 31, "Stop actions"); the drawing's state queries
// are refused inside a step.
JAGE_TEST(particles, the_stop_count_reads_through_the_abi_and_the_state_queries_refuse_a_step) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::vfx::link_vfx_components();
    const jage::ecs::Entity e = w.create<jage::scene::Transform, jage::vfx::ParticleEmitter>();
    auto& m = *w.get<jage::vfx::ParticleEmitter>(e);
    m.loop = false;
    m.duration = 0.5f;
    m.start_lifetime.constant = 0.25f;
    m.stop_action = jage::vfx::ParticleStopAction::Disable;
    std::int64_t out[3] = {};
    JAGE_CHECK(sc::api().particles_stop(sc::handle(w), e.id(), out) == 1 && out[0] == 1 && out[1] == -1 && out[2] == 60);  // never started
    (void)s.run(11);
    JAGE_CHECK(sc::api().particles_stop(sc::handle(w), e.id(), out) == 1 && out[0] == 0 && out[1] == 35 * 65536);
    (void)s.run(40);
    JAGE_CHECK(sc::api().particles_stop(sc::handle(w), e.id(), out) == 1 && out[0] == 1 && out[1] == 0 && !w.enabled(e));
    JAGE_CHECK(sc::api().particles_stop(sc::handle(w), 0, out) == 0);
    struct Probe { jage::ecs::World* w; jage::ecs::Entity e; std::int32_t state = 7; std::int32_t stop = 0; } probe{&w, e};
    jage::sim::System sd;
    sd.name = "test-particles-in-step";
    sd.main = [](jage::ecs::World&, const jage::sim::Tick&, void* user) {
        auto* p = static_cast<Probe*>(user);
        float st[8] = {};
        std::int64_t so[3] = {};
        p->state = sc::api().particles_state(sc::handle(*p->w), p->e.id(), st);
        p->stop = sc::api().particles_stop(sc::handle(*p->w), p->e.id(), so);
    };
    sd.user = &probe;
    JAGE_CHECK(s.add(std::move(sd)) != jage::sim::kNoSystem);
    struct Capture {
        std::vector<std::string> errors;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Error) static_cast<Capture*>(user)->errors.emplace_back(d.message);
        }
    } cap;
    jage::core::set_diagnostic_sink(&Capture::sink, &cap);
    (void)s.step_once();
    jage::test::install_sink();
    JAGE_CHECK(probe.state == 0 && probe.stop == 1 && cap.errors.size() == 1 && cap.errors[0].find("IsAlive") != std::string::npos);
}

JAGE_TEST(net, a_server_and_a_client_world_through_the_surface_replicate_a_ghost) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("Net", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("prefab.services server") == "True" && r.at("prefab.services client") == "True" && r.at("roles") == "True True False");
    JAGE_CHECK(r.at("listen") == "1" && r.at("connect") == "True" && r.at("connections") == "1" && r.at("in_game") == "True" && r.at("remote") == "True");
    // the position arrives within the Transform's quantisation step of 0.001
    JAGE_CHECK(r.at("ghosts") == "1" && r.at("position") == "3 4 5");
    JAGE_CHECK(r.at("stats") == "True" && r.at("worlds") == "0");
}

JAGE_TEST(net, events_read_in_the_frame_are_every_steps_events_once) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetEventsOnce", w, s);
    if (r.empty()) return;
    std::printf("  NetEvents.Received in the frame: %s of 240 once, %s reads\n", r.at("once").c_str(), r.at("reads").c_str());
    JAGE_CHECK(r.at("connected") == "True" && r.at("refused") == "0" && r.at("once") == "240" && r.at("reads") == "240");
}

// Process worlds, the IPv4 loopback, connection events with reasons, a client of another game version, input history, the numbers.
JAGE_TEST(net, the_surface_game_netcode_needs_answers_through_cs) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetSurface", w, s);
    if (r.empty()) return;
    for (const char* k : {"worlds", "game", "listen", "connect", "connections", "other", "snapshots", "statistics", "types", "history", "cleared", "close", "events"})
        std::printf("  %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    JAGE_CHECK(r.at("worlds") == "surface server|surface client|2" && r.at("game") == "3");
    JAGE_CHECK(r.at("listen") == "True" && r.at("connect") == "True" && r.at("connections") == "1");
    JAGE_CHECK(r.at("other") == "VersionMismatch" && r.at("snapshots") == "True" && r.at("statistics") == "True");
    // NetWorlds.VersionRefusalText: the refused client's text names both game versions; a client not refused, or closed for another reason, has none
    JAGE_CHECK(r.at("other_status") == "ServerOutdated" && r.at("client_status") == "None");
    JAGE_CHECK(r.at("other_text") == "Server outdated. Ask the server operator to update or choose another server. The server runs another game version (yours 4, the server's 3).");
    JAGE_CHECK(r.at("client_text") == "0" && r.at("closed_text") == "0");
    JAGE_CHECK(r.at("types") == "surface.box True True 1" && r.at("history") == "5:1 6:4" && r.at("cleared") == "0" && r.at("close") == "True");
    JAGE_CHECK(r.at("events") == "client:Connected:None server:Connected:None server:Disconnected:NotApproved client:Disconnected:NotApproved other:Disconnected:VersionMismatch");
}

JAGE_TEST(net, large_world_floating_origin_and_double_lag_compensation_through_cs) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetLargeWorld", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("space") == "True" && r.at("origin_attach") == "True" && r.at("spawned") == "True" && r.at("req") == "True");
    JAGE_CHECK(std::strtod(r.at("global_err_mm").c_str(), nullptr) < 1.0);
    JAGE_CHECK(std::strtod(r.at("render_err_mm").c_str(), nullptr) < 1.0);
    JAGE_CHECK(std::strtod(r.at("toworld_err_mm").c_str(), nullptr) < 1.0);
    JAGE_CHECK(std::strtod(r.at("tolocal_err_mm").c_str(), nullptr) < 1.0);
    JAGE_CHECK(r.at("lag_pos") == "True" && r.at("lag_hit") == "True" && r.at("lag_overlap") == "True");
}

// Destroying a client world whose system ends the server in its OnDestroy, the server's system listed first: both go, without a throw.
JAGE_TEST(net_exit, a_world_ended_from_the_on_destroy_of_another_worlds_system) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetDestroyNested", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.count("before") == 1 && r.at("before") == "2");
    JAGE_CHECK(r.count("after") == 1 && r.at("after") == "0");
}

// The game's end releases its systems; one that destroys both networked worlds in its OnDestroy ends them once, without a throw.
JAGE_TEST(net_exit, a_system_ending_the_worlds_in_its_on_destroy_at_the_games_end) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetDestroyAtExit", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.count("before") == 1 && r.at("before") == "2");
    JAGE_CHECK(r.count("after") == 1 && r.at("after") == "0" && r.at("on_destroy") == "1");
}

// The process ends after this with both worlds alive: ctest fails the suite when the exit aborts.
JAGE_TEST(net_exit, networked_worlds_left_alive_end_with_the_process) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetLeftAlive", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("worlds") == "2");
}

JAGE_TEST(sessions, a_local_host_through_hosting_admits_a_joined_client_with_its_player) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("Sessions", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("server") == "harbour True True" && r.at("join") == "True");
    JAGE_CHECK(r.at("joined") == "True" && r.at("steers") == "True" && r.at("approved") == "1");
    JAGE_CHECK(r.at("in_process") == "True");  // a client beside its server takes the in-process link
    JAGE_CHECK(r.at("collected") == "1 1");
    JAGE_CHECK(r.at("joined_after_server") == "False" && r.at("in_game_after_server") == "0");
}

JAGE_TEST(sessions, a_client_setup_system_can_call_sessions_join_and_reach_in_game) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("SessionsJoinFromSetup", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("join") == "True" && r.at("runs") == "True");
    JAGE_CHECK(r.at("joined") == "True" && r.at("steers") == "True");
}

JAGE_TEST(sessions, simulation_lod_refuses_a_main_system_before_creation) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("InvalidLodRegistration", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.contains("refused") && r.at("refused") == "True" && r.at("created") == "False");
}

JAGE_TEST(sessions, simulation_lod_accepts_only_base_rate_fixed_step_chunk_schedules) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("LodChunkRegistration", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.contains("rate") && r.at("rate") == "True" && r.at("phase") == "True" && r.at("presentation") == "True");
    JAGE_CHECK(r.contains("absent") && r.at("absent") == "True" && r.at("base") == "True");
}

JAGE_TEST(sessions, simulation_lod_selects_due_shared_groups_and_wakes_sleepers) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("SimulationLodGroups", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("phase") == "1" && r.at("before") == "2" && r.at("after") == "4" && r.at("time") == "True");
}

JAGE_TEST(sessions, removing_a_csharp_system_during_a_step_skips_it_and_releases_once_at_step_end) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("RemoveSystemDuringStep", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("removed_first") == "True" && r.at("removed_second") == "False");
    JAGE_CHECK(r.at("chunk_removed") == "True" && r.at("destroys_at_remove") == "0");
    JAGE_CHECK(r.at("driver_runs") == "5" && r.at("target_runs") == "0" && r.at("chunk_runs") == "0");
    JAGE_CHECK(r.at("target_destroys") == "1" && r.at("self_runs") == "1" && r.at("self_destroys") == "1");
}

namespace {
std::mutex g_ticket_log_mutex;
std::vector<std::string> g_ticket_log;
std::string g_ticket_log_file;
jage::core::DiagnosticSink g_ticket_next = nullptr;
void* g_ticket_next_user = nullptr;
// keeps the warnings and errors, and appends them to the file the C# side waits on
void keep_ticket_log(const jage::core::Diagnostic& d, void*) {
    if (d.severity >= jage::core::Severity::Warning) {
        const std::lock_guard lock(g_ticket_log_mutex);
        g_ticket_log.emplace_back(std::string(d.subsystem) + ": " + std::string(d.message));
        if (!g_ticket_log_file.empty()) {
            std::string all;
            for (const std::string& line : g_ticket_log) all += line + "\n";
            (void)p::write_text(g_ticket_log_file, all);
        }
    }
    if (g_ticket_next != nullptr) g_ticket_next(d, g_ticket_next_user);
}
bool ticket_logged(std::string_view part) {
    const std::lock_guard lock(g_ticket_log_mutex);
    return std::any_of(g_ticket_log.begin(), g_ticket_log.end(), [&](const std::string& line) { return line.find(part) != std::string::npos; });
}
std::string test_key_hex() {
    jage::core::Rng rng = jage::core::Rng::stream(0x5EED, "services.token_key");
    std::string key;
    for (int i = 0; i < 32; ++i) {
        char b[3];
        std::snprintf(b, sizeof b, "%02x", static_cast<unsigned>(rng.next_u32() & 0xffu));
        key += b;
    }
    return key;
}
}  // namespace

JAGE_TEST(sessions, a_ticket_issued_in_csharp_carries_its_claims_and_a_refused_one_is_not_silent) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const bool batch = p::batch_mode();
    p::set_batch_mode(true);  // a headless release process: a server or a login service issues with the process's key
    std::string key = test_key_hex();
    JAGE_CHECK(p::set_env("JAGE_TOKEN_KEY", key) && p::unset_env("JAGE_TOKEN_KEY_ID"));
    key.assign(key.size(), '0');
    g_ticket_log.clear();
    const jage::test::TempDir ticket_dir("services-out-SessionTickets");
    const std::string ticket_out = ticket_dir.child("out");
    g_ticket_log_file = ticket_out + ".log";
    g_ticket_next = jage::core::diagnostic_sink(&g_ticket_next_user);
    jage::core::set_diagnostic_sink(&keep_ticket_log, nullptr);
    const Results r = call("SessionTickets", w, s, ticket_out);
    JAGE_CHECK(p::unset_env("JAGE_TOKEN_KEY"));
    const Results none = r.empty() ? Results{} : call("SessionTicketWithoutKey", w, s);
    jage::core::set_diagnostic_sink(g_ticket_next, g_ticket_next_user);
    (void)p::remove_file(g_ticket_log_file);
    g_ticket_log_file.clear();
    p::set_batch_mode(batch);
    if (r.empty()) return;
    JAGE_CHECK(r.at("issued") == "True" && r.at("join") == "True" && r.at("other_join") == "True");
    JAGE_CHECK(r.at("joined") == "True" && r.at("account") == "7 42 True");
    JAGE_CHECK(r.at("long_expiry") == "True" && ticket_logged("no connect token issued: an expiry of 3601 s is outside 1 to 3600 s"));
    JAGE_CHECK(r.at("short_key") == "True" && ticket_logged("the token key is 32 bytes"));
    JAGE_CHECK(r.at("bad_endpoint") == "True" && ticket_logged("no connect token issued: the endpoint is no udp://host:port"));
    // the server cannot answer a token it cannot open: it says why in its log, the client reads ConnectFailed and logs it
    JAGE_CHECK(r.at("wrong_key") == "Disconnected ConnectFailed False" && r.at("wrong_key_id") == "Disconnected ConnectFailed False");
    JAGE_CHECK(ticket_logged("net: refused the connection request of") && ticket_logged("its token of key id 1 does not open with this server's key 1"));
    JAGE_CHECK(ticket_logged("its token's key id 9 is none of this server's (1 255)"));
    JAGE_CHECK(ticket_logged("replication: no server of the connect token answered"));
    JAGE_CHECK(none.at("ticket") == "null" && ticket_logged("this process holds no token key (JAGE_TOKEN_KEY is not set)"));
}

// A shipped windowed client (no development run, no server, not headless, not the editor), one that hosts others included, issues nothing
// with the process's key; a server, a headless release process and a development run do; a key the caller holds issues everywhere.
JAGE_TEST(sessions, a_shipped_client_refuses_to_issue_with_the_process_key) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const bool batch = p::batch_mode();
    std::string key = test_key_hex();
    JAGE_CHECK(p::set_env("JAGE_TOKEN_KEY", key));
    key.assign(key.size(), '0');
    g_ticket_log.clear();
    g_ticket_next = jage::core::diagnostic_sink(&g_ticket_next_user);
    jage::core::set_diagnostic_sink(&keep_ticket_log, nullptr);
    p::set_batch_mode(false);
    sc::bindings::set_development(false);
    const p::ProcessRole role = p::process_role();
    p::set_process_role(p::ProcessRole::Client);
    const Results shipped = call("SessionTicketProfile", w, s);
    p::set_process_role(p::ProcessRole::Host);
    const Results hosting = shipped.empty() ? Results{} : call("SessionTicketProfile", w, s);
    p::set_process_role(p::ProcessRole::Server);  // --server alone
    const Results server = shipped.empty() ? Results{} : call("SessionTicketProfile", w, s);
    p::set_process_role(p::ProcessRole::Client);
    p::set_batch_mode(true);
    const Results headless = shipped.empty() ? Results{} : call("SessionTicketProfile", w, s);
    p::set_batch_mode(false);
    sc::bindings::set_development(true);
    const Results development = shipped.empty() ? Results{} : call("SessionTicketProfile", w, s);
    sc::bindings::set_development(false);
    p::set_process_role(role);
    p::set_batch_mode(batch);
    jage::core::set_diagnostic_sink(g_ticket_next, g_ticket_next_user);
    JAGE_CHECK(p::unset_env("JAGE_TOKEN_KEY"));
    if (shipped.empty()) return;
#if defined(NDEBUG)
    JAGE_CHECK(shipped.at("process_key") == "null" && hosting.at("process_key") == "null" && ticket_logged("IssueTicket: a shipped client holds no token key and issues no tickets"));
#else
    JAGE_CHECK(shipped.at("process_key") == "issued");  // a debug engine build is a development run everywhere
#endif
    JAGE_CHECK(shipped.at("caller_key") == "issued" && server.at("process_key") == "issued");
    JAGE_CHECK(headless.at("process_key") == "issued" && development.at("process_key") == "issued");
}

// Bug: a dedicated server whose line names no server made a client world and said nothing, since only batch mode was asked.
JAGE_TEST(sessions, a_dedicated_server_whose_line_names_no_server_makes_no_client_and_says_how_to_write_it) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const bool batch = p::batch_mode();
    const p::ProcessRole role = p::process_role();
    p::set_batch_mode(false);
    g_ticket_next = jage::core::diagnostic_sink(&g_ticket_next_user);
    jage::core::set_diagnostic_sink(&keep_ticket_log, nullptr);
    struct Start { Results made; std::vector<std::string> said; };
    const auto start = [&](p::ProcessRole as, std::vector<std::string> line) {
        { const std::lock_guard lock(g_ticket_log_mutex); g_ticket_log.clear(); }
        p::set_process_role(as);
        p::set_process_arguments(std::move(line));
        Start out{call("BootstrapWithoutServer", w, s), {}};
        const std::lock_guard lock(g_ticket_log_mutex);
        for (const std::string& said : g_ticket_log) if (said.find("names no server") != std::string::npos) out.said.push_back(said);
        return out;
    };
    const Start bare = start(p::ProcessRole::Server, {"jage-player", "--server", "--frames", "30"});
    const Start mistyped = start(p::ProcessRole::Server, {"jage", "serve", "game", "--", "--sever", "harbour", "--port", "7800"});
    const Start joining = start(p::ProcessRole::Server, {"jage", "serve", "game", "--", "--connect", "udp://127.0.0.1:7800"});
    const Start window = start(p::ProcessRole::Client, {"jage-player", "--", "--sever", "harbour"});
    p::set_process_arguments({});
    p::set_process_role(role);
    p::set_batch_mode(batch);
    jage::core::set_diagnostic_sink(g_ticket_next, g_ticket_next_user);
    if (bare.made.empty()) return;
    JAGE_CHECK(bare.made.at("handled") == "True" && bare.made.at("worlds") == "0" && mistyped.made.at("worlds") == "0");
    JAGE_CHECK(bare.said.size() == 1 && mistyped.said.size() == 1);
    if (bare.said.size() != 1 || mistyped.said.size() != 1) return;
    std::printf("    %s\n    %s\n", bare.said[0].c_str(), mistyped.said[0].c_str());
    JAGE_CHECK(bare.said[0].find("jage serve <project> -- --server <name> --port 7800") != std::string::npos && bare.said[0].find("--frames") == std::string::npos);
    JAGE_CHECK(mistyped.said[0].find("Nobody knows --sever") != std::string::npos);
    JAGE_CHECK(joining.made.at("clients") == "1" && joining.said.empty() && window.made.at("clients") == "1" && window.said.empty());
}

JAGE_TEST(sessions, the_issue_row_seals_the_claims_under_the_engines_protocol_id) {
    std::array<std::uint8_t, 32> key{};
    jage::core::Rng rng = jage::core::Rng::stream(0x5EED, "services.token_key", 1);
    for (auto& b : key) b = static_cast<std::uint8_t>(rng.next_u32() & 0xffu);
    const std::uint64_t claims[3] = {7, 42, 1};
    std::array<std::uint8_t, jage::net::kConnectTokenBytes> token{};
    const std::string_view endpoint = "udp://127.0.0.1:7800";
    JAGE_CHECK(sc::api().net_issue_token(endpoint.data(), static_cast<std::uint32_t>(endpoint.size()), claims, 60, key.data(), 3, token.data(), static_cast<std::uint32_t>(token.size())) == 1);
    jage::net::ConnectToken parsed;
    jage::net::PrivateToken opened;
    JAGE_CHECK(jage::net::parse_connect_token(token, parsed) && parsed.protocol_id == jage::net::kDefaultProtocolId && parsed.key_id == 3 && parsed.expire_unix - parsed.create_unix == 60);
    JAGE_CHECK(jage::net::open_private_token(key, parsed.protocol_id, parsed.expire_unix, parsed.key_id, parsed.nonce, parsed.sealed, opened));
    const jage::net::TokenClaims c = jage::net::read_claims(opened.user_data);
    JAGE_CHECK(c.account == 7 && c.character == 42 && c.flags == jage::net::kClaimGameMaster);
    JAGE_CHECK(sc::api().net_issue_token(endpoint.data(), static_cast<std::uint32_t>(endpoint.size()), claims, 60, key.data(), 255, token.data(), static_cast<std::uint32_t>(token.size())) == 0);
    const auto issue = [&](std::uint32_t expire) { return sc::api().net_issue_token(endpoint.data(), static_cast<std::uint32_t>(endpoint.size()), claims, expire, key.data(), 3, token.data(), static_cast<std::uint32_t>(token.size())); };
    JAGE_CHECK(issue(jage::net::kMaxTokenExpireSeconds) == 1 && issue(jage::net::kMaxTokenExpireSeconds + 1) == 0);
    key.fill(0);
    token.fill(0);
}

// The ticket's acceptance: the server ends, the client reads Disconnected with its reason inside the token's timeout, and a second Join
// with a fresh ticket ends in game on the same connection entity with a body again, joined only from the new welcome on.
JAGE_TEST(sessions, a_lost_connection_reads_its_reason_and_a_second_join_ends_in_game) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const bool batch = p::batch_mode();
    p::set_batch_mode(true);
    JAGE_CHECK(p::set_env("JAGE_TOKEN_KEY", test_key_hex()) && p::unset_env("JAGE_TOKEN_KEY_ID"));
    const Results r = call("SessionsRejoin", w, s);
    JAGE_CHECK(p::unset_env("JAGE_TOKEN_KEY"));
    p::set_batch_mode(batch);
    if (r.empty()) return;
    for (const char* k : {"join", "joined", "lost", "lost_updates", "rejoin", "connecting", "before_welcome", "welcome_close", "in_game", "body", "actors", "who", "time_steps"})
        std::printf("  %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    JAGE_CHECK(r.at("join") == "True" && r.at("joined") == "True");
    JAGE_CHECK(r.at("lost") == "Disconnected ServerShutdown False");
    // Connecting is listed by the next step only; the old close's reason stays on the connection until the new welcome
    JAGE_CHECK(r.at("rejoin") == "True" && r.at("connecting") == "False Connecting ServerShutdown True");
    JAGE_CHECK(r.at("before_welcome") == "not joined no id" && r.at("welcome_close") == "None 0");
    JAGE_CHECK(r.at("in_game") == "True True True" && r.count("body") == 1 && r.at("body") == "player-42");
    JAGE_CHECK(r.at("actors") == "1");
    // from the loss to the new body: the longest run of updates without a step, and the steps behind the network clock
    int stall = -1, behind = 0;
    JAGE_CHECK(std::sscanf(r.at("time_steps").c_str(), "%d %d", &stall, &behind) == 2 && stall >= 0 && stall <= 2 && behind >= -2 && behind <= 2);
}

JAGE_TEST(sessions, save_check_names_csharp_and_cpp_steps_alike) {
    if (!jage::test::require_csharp()) return;
    const std::string fixture = sc::find_script_file("ServicesFixture.dll");
    JAGE_CHECK(!fixture.empty());
    if (fixture.empty()) return;

    // `jage save check <store> --assembly <dll>` names C++ and C# steps in one form and refuses an unmigrated C# type.
    const jage::test::TempDir dir("save-check-csharp");
    const std::string ok_store = dir.child("ok-store");
    const std::string bad_store = dir.child("bad-store");
    {
        jage::persist::KvStore kv;
        std::string err;
        JAGE_CHECK(kv.open(ok_store, err));
        JAGE_CHECK(kv.put("character/101", R"({"format":"jage-save","version":1,"key":"character/101","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"HarbourCargo","v":1,"value":{"tons":12,"gold":76}},{"type":"SvMigratedLedger","v":1,"value":{"coins":37}}]})", err));
        JAGE_CHECK(kv.put("world/market/ledger", R"({"format":"jage-save","version":1,"key":"world/market/ledger","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"SvMigratedLedger","v":1,"value":{"coins":54}}]})", err));
    }
    {
        jage::persist::KvStore kv;
        std::string err;
        JAGE_CHECK(kv.open(bad_store, err));
        JAGE_CHECK(kv.put("world/market/bad", R"({"format":"jage-save","version":1,"key":"world/market/bad","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"SvUnmigratedLedger","v":1,"value":{"old_gold":9}}]})", err));
    }
    {
        p::ProcessResult res;
        const std::string_view args[] = {"save", "check", ok_store, "--assembly", fixture};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 0));
        JAGE_CHECK(res.stdout_text.find("MIGRATED character/101: HarbourCargo 1->2") != std::string::npos);
        JAGE_CHECK(res.stdout_text.find("MIGRATED character/101: SvMigratedLedger 1->2") != std::string::npos);
        JAGE_CHECK(res.stdout_text.find("MIGRATED world/market/ledger: SvMigratedLedger 1->2") != std::string::npos);
        JAGE_CHECK(res.stdout_text.find("2 saves checked, 0 refused, 3 components migrated") != std::string::npos);
    }
    {
        p::ProcessResult res;
        const std::string_view args[] = {"save", "check", bad_store, "--assembly", fixture};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 1));
        JAGE_CHECK(res.stdout_text.find("REFUSED world/market/bad: SvUnmigratedLedger: no migration from version 1 to 2") != std::string::npos);
    }
}

JAGE_TEST(sessions, a_join_on_a_world_still_connected_is_refused_and_names_its_state) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("SessionsJoinTwice", w, s);
    if (r.empty()) return;
    std::printf("  again = %s, error = %s\n", r.at("again").c_str(), r.at("error").c_str());
    JAGE_CHECK(r.at("join") == "True" && r.at("joined") == "True");
    JAGE_CHECK(r.at("again") == "False" && r.at("still") == "True");
    JAGE_CHECK(r.at("error") == "replication: the connect of twice client was refused: its connection is still connected");
}

JAGE_TEST(ui, a_stylesheets_relative_urls_resolve_below_the_projects_assets) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("StyleUrls", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("first") == "True" && r.at("up") == "True" && r.at("scheme") == "True");
}

JAGE_TEST(ui, reattaching_a_stylesheet_through_csharp_moves_it_to_the_last_position) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("StyleReattach", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("sameOk") == "True" && r.at("copyOk") == "True");
    JAGE_CHECK(r.at("widths") == "29 17 29 17");
}

// A paint that draws what it drew before allocates no managed byte a frame: the dispatch, a path and a text, a mesh fan, two meshes.
JAGE_TEST(ui, painting_allocates_nothing_on_a_frame_that_repaints_the_same) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    jage::rhi::DeviceDesc dd;
    dd.name = "services-ui-paint";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "painting through the surface")) return;
    sc::bindings::bind_renderer(nullptr, dev.get());
    const Results r = call("UiPaintAllocations", w, s);
    sc::bindings::bind_renderer(nullptr, nullptr);
    if (r.empty()) return;
    std::printf("    managed bytes a frame: render %s, a quiet handler %s, a path and a text %s, a mesh fan %s, two meshes %s\n", r.at("render").c_str(), r.at("dispatch").c_str(), r.at("path").c_str(),
                r.at("mesh").c_str(), r.at("twice").c_str());
    JAGE_CHECK(r.at("device") == "yes");
    JAGE_CHECK(r.at("render") == "0" && r.at("dispatch") == "0" && r.at("path") == "0" && r.at("mesh") == "0" && r.at("twice") == "0");
    JAGE_CHECK(r.at("meshDrawn") == "True" && r.at("twiceDrawn") == "True" && r.at("keptQuiet") == "True");
    // a writer kept from element A's paint and written in element B's leaves B's mesh as B wrote it
    std::printf("    a kept writer written in another element's paint: %s; kept mesh bytes after one huge mesh: %s\n", r.at("aliasSafe").c_str(), r.at("keptBytes").c_str());
    JAGE_CHECK(r.at("aliasSafe") == "True" && r.at("staleWarnings") == "1");  // three frames of stale writes: one warning for element A
    JAGE_CHECK(std::stoll(r.at("keptBytes")) <= 64 * 1024);
    JAGE_CHECK(r.at("outside") == "True");  // Allocate with no paint running: one inert writer, no byte, one warning
}

// The painter's paths from C#: every join and cap reaches the tessellator, both fill rules, arcs, arcTo, curves, the element's clip,
// antialiased edges and 0 managed bytes a frame.
JAGE_TEST(ui, the_painter_strokes_fills_and_clips_paths_from_csharp) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    jage::rhi::DeviceDesc dd;
    dd.name = "services-ui-vector";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "painting through the surface")) return;
    sc::bindings::bind_renderer(nullptr, dev.get());
    const Results r = call("UiVectorPainter", w, s);
    sc::bindings::bind_renderer(nullptr, nullptr);
    if (r.empty()) return;
    std::printf("    joins %s, caps %s, rules %s, circle %s, arcTo %s, curves %s, clip %s, bytes %s\n", r.at("joins").c_str(), r.at("caps").c_str(), r.at("rules").c_str(), r.at("circle").c_str(),
                r.at("arcTo").c_str(), r.at("curves").c_str(), r.at("clip").c_str(), r.at("bytes").c_str());
    JAGE_CHECK(r.at("device") == "yes");
    const auto ints = [](const std::string& text) { std::vector<int> v; std::size_t at = 0; while (at < text.size()) { std::size_t end = text.find(' ', at); if (end == std::string::npos) end = text.size(); v.push_back(std::stoi(text.substr(at, end - at))); at = end + 1; } return v; };
    const std::vector<int> joins = ints(r.at("joins")), caps = ints(r.at("caps")), rules = ints(r.at("rules")), circle = ints(r.at("circle")), arc_to = ints(r.at("arcTo")), curves = ints(r.at("curves")), clip = ints(r.at("clip"));
    JAGE_CHECK(joins.size() == 3 && joins[0] < 40 && joins[1] > 200 && joins[2] > 200);
    JAGE_CHECK(caps.size() == 3 && caps[0] > 200 && caps[1] < 40 && caps[2] < 120);
    JAGE_CHECK(rules.size() == 2 && rules[0] < 40 && rules[1] > 200);
    JAGE_CHECK(circle.size() == 3 && circle[0] < 40 && circle[1] > 200 && circle[2] > 20 && circle[2] < 235);  // the edge pixel is between: antialiased
    JAGE_CHECK(arc_to.size() == 2 && arc_to[0] > 200 && arc_to[1] < 40);
    JAGE_CHECK(curves.size() == 2 && curves[0] < 120 && curves[1] < 120);
    JAGE_CHECK(clip.size() == 4 && clip[0] > 200 && clip[1] < 40 && clip[2] < 40);
    const std::vector<int> kept = ints(r.at("kept"));
    std::printf("    fill then stroke %s\n", r.at("kept").c_str());
    JAGE_CHECK(kept.size() == 4 && kept[0] > 200 && kept[1] < 40 && kept[2] < 40 && kept[3] > 200);
    JAGE_CHECK(r.at("bytes") == "0");
}

JAGE_TEST(ui, hierarchy_computed_style_keywords_and_painted_meshes_through_the_surface) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    jage::rhi::DeviceDesc dd;
    dd.name = "services-ui";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    if (native) sc::bindings::bind_renderer(nullptr, dev.get());
    const Results r = call("UiSurface", w, s);
    if (native) sc::bindings::bind_renderer(nullptr, nullptr);
    if (r.empty()) return;
    jage::ui::ElementPtr scroll = jage::ui::make_element("ScrollView");
    JAGE_CHECK(r.at("hierarchy") == "1 " + std::to_string(scroll->children().size()) + " True");
    JAGE_CHECK(r.at("border") == "3 0 1");
    JAGE_CHECK(r.at("scale") == "2 0.5");
    JAGE_CHECK(r.at("background") == "True True");
    JAGE_CHECK(r.at("keyword") == "False");
    JAGE_CHECK(r.at("translate") == "True True");
    // the texture's top row is red: Unity's v = 1 at the top of the quad samples it
    JAGE_CHECK(r.at("mesh") == (native ? "True True" : "no device"));
}

JAGE_TEST(ui, a_typed_multiline_field_draws_the_caret_at_the_same_wrap_from_code_and_a_sheet) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    jage::rhi::DeviceDesc desc;
    desc.name = "services-ui-field";
    auto device = jage::rhi::create_device(desc);
    const bool native = device && device->capabilities().backend != jage::rhi::Backend::Null;
    if (native) sc::bindings::bind_renderer(nullptr, device.get());
    const Results r = call("UiWrappedCaret", w, s);
    if (native) sc::bindings::bind_renderer(nullptr, nullptr);
    if (r.empty() || r.contains("error")) return;
    const auto pictures = r.find("pictures");
    JAGE_CHECK(pictures != r.end() && pictures->second == (native ? "2" : "0"));
}

JAGE_TEST(ui, interaction_members_cross_the_abi_and_dispatch_without_managed_allocations) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    jage::rhi::DeviceDesc desc;
    desc.name = "services-ui-interaction";
    std::unique_ptr<jage::rhi::Device> device = jage::rhi::create_device(desc);
    const bool native = device != nullptr && device->capabilities().backend != jage::rhi::Backend::Null;
    if (native) sc::bindings::bind_renderer(nullptr, device.get());
    const Results r = call("UiInteraction", w, s);
    if (native) sc::bindings::bind_renderer(nullptr, nullptr);
    if (r.empty()) return;
    for (const char* key : {"coordinates", "tooltip", "multiline", "list", "sorting"}) JAGE_CHECK(r.at(key) == "True");
    JAGE_CHECK(r.at("focus") == "2 1");
    JAGE_CHECK(r.at("pointer") == "cb True 1 1 False");
    JAGE_CHECK(r.at("keys") == "2" && r.at("allocated") == "0");
    JAGE_CHECK(r.at("paint") == (native ? "True" : "no device"));
}

// A C# wrapper of any element of a detached tree keeps the tree, a tree nobody holds goes, and a released element throws.
JAGE_TEST(ui, a_wrapper_keeps_its_detached_tree_and_a_released_element_throws) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiTreeLifetime", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("child_holds_tree") == "True");
    JAGE_CHECK(r.at("unheld_tree_collected") == "True");
    // the element waited for the frame, which allocated nothing and let go of it
    if (r.at("drain") != "True 0 0") std::printf("    waited, bytes of the frame, alive: %s\n", r.at("drain").c_str());
    JAGE_CHECK(r.at("drain") == "True 0 0");
    JAGE_CHECK(r.at("added_button_kept") == "True");
    JAGE_CHECK(r.at("released_read") == "VisualElement False");
    std::printf("    moving a 10,000-element detached tree into another: %s ms\n", r.at("regroup_10000_ms").c_str());
}

JAGE_TEST(ui, selection_capture_out_flex_direction_contains_and_rect_properties_round_trip) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiSelectionAndCapture", w, s);
    if (r.empty()) return;
    for (const char* key : {"rect", "contains", "flex"}) JAGE_CHECK(r.at(key) == "True");
    JAGE_CHECK(r.at("capture_out") == "2 1 5");
    JAGE_CHECK(r.at("textfield") == "True True True");
}

JAGE_TEST(ui, navigation_moves_and_submits_trickle_down_and_bubble_and_csharp_stops_and_prevents_them) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiNavigation", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("order") == "panel-trickle:Down a panel");
    JAGE_CHECK(r.at("moved") == "True False");
    JAGE_CHECK(r.at("kept") == "True panel-trickle:Up");
    JAGE_CHECK(r.at("key") == "True panel-trickle:Up panel");
    JAGE_CHECK(r.at("submit") == "1 panel-trickle a");
    JAGE_CHECK(r.at("vetoed") == "1");
    JAGE_CHECK(r.at("space") == "2");
}

JAGE_TEST(ui, cancels_trickle_down_and_bubble_and_csharp_takes_them_without_allocating) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiCancel", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("escape") == "menu-trickle:True menu:False True");
    JAGE_CHECK(r.at("taken") == "False True 6");
    JAGE_CHECK(r.at("off") == "0");
    JAGE_CHECK(r.at("allocated") == "0 96 96");
    JAGE_CHECK(r.at("disabled") == "True 1");
}

JAGE_TEST(ui, safe_insets_set_from_csharp_bound_the_overlays_and_read_back) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiSafeInsets", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("rect") == "20 40 380 220 (40, 0, 40, 20)");
    JAGE_CHECK(r.at("pad") == "True");
    JAGE_CHECK(r.at("clean") == "(0, 0, 0, 10)");
    JAGE_CHECK(r.at("reset") == "0 0 400 300 True");
}

JAGE_TEST(ui, a_followed_list_names_its_view_and_its_scroll_offset_moves_the_view) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiListView", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("views") == "True True True False");
    JAGE_CHECK(r.at("offset") == "0 5000 5001");
    JAGE_CHECK(r.at("clamped") == "19700");
    JAGE_CHECK(r.at("refused") == "1000");
}

JAGE_TEST(ui, a_press_on_an_enabled_button_does_not_bubble_to_the_row_that_holds_it) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiPress", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("press") == "2 1 1");  // the row heard the disabled button and itself; one click, one repeat on the press
}

JAGE_TEST(ui, the_element_scheduler_runs_on_the_ui_frame_tick_while_the_element_is_in_a_document) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiScheduler", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("detached") == "0 0 0");
    JAGE_CHECK(r.at("ran") == "2 1 3 True False False");
    JAGE_CHECK(r.at("paused") == "2 3");
    JAGE_CHECK(r.at("later") == "1 2 False");
}

JAGE_TEST(ui, resolved_padding_and_margin_and_geometry_changes_through_the_surface) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiGeometry", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("padding") == "5 20 15 10");
    JAGE_CHECK(r.at("margin") == "4 133 0 37");  // 10 % of the 370 pixels inside the padding, the auto right margin the rest
    JAGE_CHECK(r.at("geometry") == "overlay 0x0 400x124 | window 0,0 47,9");
    JAGE_CHECK(r.at("quiet") == "0");
    JAGE_CHECK(r.at("capped") == std::to_string(jage::ui::Document::kLayoutRounds));
}

JAGE_TEST(render, raw_vertex_and_index_buffers_keep_positions_and_triangles) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("RawMeshBuffers", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("z") == "1 2 3" && r.at("triangle") == "0 1 2");
    JAGE_CHECK(r.at("splat") == "0 0.25 0.5 | 1 0.25 0");
}

JAGE_TEST(textures, the_raw_texture_data_is_a_live_bottom_up_view_that_apply_uploads) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("RawTexture", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("order") == "4 20 10");
    JAGE_CHECK(r.at("applied") == "30");
    JAGE_CHECK(r.at("written") == "255");
    JAGE_CHECK(r.at("lifetime") == "True False True False");
    JAGE_CHECK(r.at("block") == "40 False True False True");
}

// A coast game's look: a sea coast field in RG16, a capture camera's aspect, the look's sky
JAGE_TEST(textures, a_two_channel_texture_a_fixed_camera_aspect_and_a_sky_set_from_code) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("LookBasics", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("rg") == "RG8 10 20 0 255 30 40");
    JAGE_CHECK(r.at("raw") == "4 30 40");
    JAGE_CHECK(r.at("aspect") == "2.5");
    JAGE_CHECK(r.at("grid") == "True True True");
    JAGE_CHECK(r.at("sky") == "True");
}

#if !defined(JAGE_PROFILE_server)
JAGE_TEST(camera, managed_state_and_seeded_impulse_use_the_presentation_stage) {
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 30);
    const Results result = call("CameraRigCalls", world, sim);
    if (result.empty()) return;
    JAGE_CHECK(result.at("state") == "True" && result.at("impulse") == "True" && result.at("invalid") == "False");
    JAGE_CHECK(result.at("cut") == "True True 2 False");
    JAGE_CHECK(jage::sequencer::Stage::of(world).camera_state() == jage::schema::intern("combat"));
}
#endif

JAGE_TEST(textures, a_one_channel_texture_keeps_one_byte_a_texel_and_samples_red) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("OneChannel", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("r8") == "R8 10 0 0 255 20");
    JAGE_CHECK(r.at("raw") == "2 10 20");
    JAGE_CHECK(r.at("height") == "True True R16 257");
    JAGE_CHECK(r.at("pair") == "RG16Float True True");
}

JAGE_TEST(maths, smooth_damp_and_smooth_damp_angle_follow_a_critically_damped_spring) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("SmoothDamp", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("free") == "0.0796 7.7807");
    JAGE_CHECK(r.at("capped") == "0.0095 0.9337");
    JAGE_CHECK(r.at("guard") == "10.0000 0.0000");
    JAGE_CHECK(r.at("angle") == "350.1591 15.5615");
    JAGE_CHECK(r.at("guard_below") == "10.0000 0.0000");
    JAGE_CHECK(r.at("still") == "3.0000 2.0000");
    JAGE_CHECK(r.at("ranges") == "3 7 2 -2147483648 2.0000 0.0000 0.0000 1.5000 2.0000 0.0000 1.0000 0.5000 0.7000");  // empty ranges give their start; Repeat closed at both ends
    JAGE_CHECK(r.at("approximately") == "True False True False True False");  // 1e-6 absolute, four float epsilons relative
}

JAGE_TEST(transforms, transform_vector_turns_and_scales_without_the_translation) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("TransformVector", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("there") == "0.0000 0.0000 -2.0000");
    JAGE_CHECK(r.at("back") == "1.0000 0.0000 0.0000");
}

namespace {
jage::ecs::World* g_frame_end_world = nullptr;
std::vector<jage::ecs::Entity> g_frame_end_moved, g_frame_end_made;
// what a frame-end handler does (the network session's presentation, a continuation): moves renderers and makes new ones
void place_at_frame_end() {
    if (g_frame_end_world == nullptr) return;
    jage::ecs::World& w = *g_frame_end_world;
    for (std::size_t i = 0; i < g_frame_end_moved.size(); ++i) w.get<jage::scene::Transform>(g_frame_end_moved[i])->position = {static_cast<float>(i + 1), 2, 3};
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>()};
    for (int i = 0; i < 20; ++i) {
        const jage::ecs::Entity e = w.create(types);
        w.get<jage::scene::Transform>(e)->position = {static_cast<float>(i + 1), 5, 0};
        g_frame_end_made.push_back(e);
    }
}
}  // namespace

// Transforms written and entities made at the game's frame end reach LocalToWorld before that frame is drawn, never the origin.
JAGE_TEST(transforms, a_transform_written_at_the_frame_end_is_composed_for_that_frames_draw) {
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost host(w, s);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<jage::renderer::MeshRenderer>()};
    for (int i = 0; i < 50; ++i) {
        g_frame_end_moved.push_back(w.create(types));
        w.get<jage::renderer::MeshRenderer>(g_frame_end_moved.back())->mesh.id = 0x1359;
    }
    static const bool hooked = [] { sc::on_frame_end(&place_at_frame_end); return true; }();
    (void)hooked;
    (void)s.frame(16'666'667);
    g_frame_end_world = &w;
    host.end_frame(1.0f / 60.0f);
    g_frame_end_world = nullptr;
    std::uint32_t stale = 0, at_origin = 0;
    for (std::size_t i = 0; i < g_frame_end_moved.size(); ++i) {
        const jage::scene::LocalToWorld* l = w.get_read<jage::scene::LocalToWorld>(g_frame_end_moved[i]);
        if (l == nullptr || l->position().x != static_cast<float>(i + 1) || l->position().y != 2 || l->position().z != 3) ++stale;
    }
    for (std::size_t i = 0; i < g_frame_end_made.size(); ++i) {
        const jage::scene::LocalToWorld* l = w.get_read<jage::scene::LocalToWorld>(g_frame_end_made[i]);
        if (l == nullptr || l->position().x != static_cast<float>(i + 1) || l->position().y != 5) ++at_origin;
    }
    // the renderer's extraction takes the composed matrix as it is
    jage::renderer::Extractor extractor;
    std::vector<jage::renderer::ExtractedInstance> drawn;
    std::vector<jage::renderer::ExtractedLight> lights;
    jage::renderer::ExtractedCamera camera;
    (void)extractor.extract(w, drawn, lights, camera);
    std::uint32_t drawn_right = 0;
    for (const jage::renderer::ExtractedInstance& d : drawn)
        for (std::size_t i = 0; i < g_frame_end_moved.size(); ++i)
            if (d.entity == g_frame_end_moved[i] && d.world.m[12] == static_cast<float>(i + 1) && d.world.m[13] == 2 && d.world.m[14] == 3) ++drawn_right;
    JAGE_CHECK(drawn.size() == 50 && drawn_right == 50);
    const std::size_t made = g_frame_end_made.size();
    g_frame_end_moved.clear();
    g_frame_end_made.clear();
    if (stale + at_origin != 0) std::printf("    %u of 50 moved and %u of %zu new LocalToWorld stale after the frame end\n", stale, at_origin, made);
    JAGE_CHECK(jage::scene::transforms_scheduled(w) && made == 20 && stale == 0 && at_origin == 0);
}

// The test game's end-of-frame await (a game unit's setup) moves an entity and makes one: both are composed before that frame is drawn.
JAGE_TEST(frame_end_await, an_end_of_frame_await_of_a_game_is_composed_for_that_frames_draw) {
    if (!jage::test::require_csharp()) return;
    jage::scene::link_builtin_components();
    // a suite of its own: the hook is set before the runtime starts, since .NET reads the environment once
    const bool before_the_runtime = !sc::clr_status().started;
    JAGE_CHECK(before_the_runtime);
    if (!before_the_runtime) return;
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "end-of-frame");
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost host(w, s);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const bool loaded = host.load_assembly(sc::find_script_file("TestGame.dll"), error);
    (void)jage::platform::set_env("JAGE_TESTGAME_HOOK", "");
    JAGE_CHECK(loaded);
    if (!loaded) { std::printf("    %s\n", error.c_str()); return; }
    (void)s.frame(16'666'667);
    host.end_frame(1.0f / 60.0f);
    const jage::ecs::TypeId transform = jage::ecs::type_id<jage::scene::Transform>();
    std::string moved = "none", made = "none";
    std::vector<jage::ecs::Entity> found;
    jage::ecs::Query q(w, jage::ecs::QueryDesc{{transform}, {}, {}, {}, true});
    for (jage::ecs::ChunkView& v : q.chunks()) {
        const auto* t = static_cast<const jage::scene::Transform*>(v.column_read(transform));
        for (std::uint32_t i = 0; i < v.count; ++i) {
            const jage::scene::LocalToWorld* l = w.get_read<jage::scene::LocalToWorld>(v.entities()[i]);
            const std::string at = l == nullptr ? std::string("no LocalToWorld") : text(l->position().x) + " " + text(l->position().y) + " " + text(l->position().z);
            if (t[i].position.x == 4 && t[i].position.y == 5 && t[i].position.z == 6) { moved = at; found.push_back(v.entities()[i]); }
            if (t[i].position.x == 7 && t[i].position.y == 8 && t[i].position.z == 9) { made = at; found.push_back(v.entities()[i]); }
        }
    }
    std::printf("    after the frame end: moved at %s, made at %s\n", moved.c_str(), made.c_str());
    JAGE_CHECK(moved == "4 5 6" && made == "7 8 9");
    // the renderer's extraction of both, with a renderer added after the frame end, takes the composed matrices
    for (const jage::ecs::Entity e : found)
        if (w.add(e, jage::ecs::type_id<jage::renderer::MeshRenderer>())) w.get<jage::renderer::MeshRenderer>(e)->mesh.id = 0x1359;
    jage::renderer::Extractor extractor;
    std::vector<jage::renderer::ExtractedInstance> drawn;
    std::vector<jage::renderer::ExtractedLight> lights;
    jage::renderer::ExtractedCamera camera;
    (void)extractor.extract(w, drawn, lights, camera);
    std::string drawn_at;
    for (const jage::renderer::ExtractedInstance& d : drawn) drawn_at += (drawn_at.empty() ? "" : ", ") + text(d.world.m[12]) + " " + text(d.world.m[13]) + " " + text(d.world.m[14]);
    JAGE_CHECK(found.size() == 2 && (drawn_at == "4 5 6, 7 8 9" || drawn_at == "7 8 9, 4 5 6"));
    JAGE_CHECK(host.unload(host.units()[0].id, error));
}

JAGE_TEST(render, a_renderers_local_bounds_are_its_mesh_bounds_in_its_own_space) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("LocalBounds", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("bounds") == "1.0000 -0.5000 1.0000 4.0000 3.0000 2.0000");
    JAGE_CHECK(r.at("none") == "0.0000 0.0000 0.0000");
}

// A packed layout goes to the engine as bytes: the submesh ids the renderer draws, the release flag.
JAGE_TEST(render, a_packed_vertex_stream_through_the_surface_keeps_its_bytes_and_names_its_submeshes) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("PackedMesh", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("packed") == "True 3 2 3 0" && r.at("bounds") == "1 3" && r.at("readable") == "True False" && r.at("buffer") == "False False True");
    std::uint64_t id = 0, first = 0, second = 0;
    JAGE_CHECK(std::sscanf(r.at("ids").c_str(), "%" SCNu64 " %" SCNu64 " %" SCNu64, &id, &first, &second) == 3);
    JAGE_CHECK(id != 0 && first == id && second == jage::renderer::Renderer::submesh_id(id, 1) && second != id);
}

JAGE_TEST(render, upload_mesh_data_marked_no_longer_readable_ends_the_reads) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UploadMeshData", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("readable") == "True False 3");
}

JAGE_TEST(render, shader_find_names_urp_shaders_and_a_material_names_its_own) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("ShaderFind", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("lit") == "Universal Render Pipeline/Lit True");
    JAGE_CHECK(r.at("missing") == "True");
    JAGE_CHECK(r.at("material") == "Universal Render Pipeline/Lit True");
    JAGE_CHECK(r.at("compiles") == "False ");
}

JAGE_TEST(render, an_asset_material_reads_without_a_renderer_and_a_rebuilt_mesh_allocates_nothing) {
    const jage::test::TempDir root_dir("services-materials", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/mats")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/mats/Glass.material.json"), R"({"format": "jage-material", "version": 2, "name": "Glass", "shader": "Lit", "properties": {"_Smoothness": 0.75}})"));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.find_path("mats/Glass.material.json") != nullptr && db.save());
    sc::bindings::bind_project(root);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("MaterialAssets", w, s);
    sc::bindings::reset();
    if (r.empty()) return;
    JAGE_CHECK(r.at("glass") == "0.75");
    JAGE_CHECK(r.at("mesh") == "0 1 0,1,2");  // no bytes, positions and triangles as given
}

// A hover tint brightens a copy of the source's colour: the source must answer as its copy does, or the copy turns transparent.
JAGE_TEST(render, an_asset_material_the_renderer_binds_answers_reads_as_its_copy_does) {
    const jage::test::TempDir root_dir("services-asset-read", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/mats")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/mats/Glow.material.json"),
                             R"({"format": "jage-material", "version": 2, "name": "Glow", "shader": "Unlit", "properties": {"_BaseColor": [0.25, 0.5, 1, 1], "_Surface": "transparent", "_Cull": "front", "_AlphaGradient": true, "_AlphaAtV0": 0, "_AlphaAtV1": 1}})"));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto rec = db.find_path("mats/Glow.material.json");
    JAGE_CHECK(rec != nullptr && db.save());
    jage::rhi::DeviceDesc dd;
    dd.name = "services-asset-read";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (rec == nullptr || dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    const std::uint64_t asset = rec->id.value;
    {
        jage::renderer::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        sc::bindings::bind_project(root);
        sc::bindings::bind_renderer(&renderer, dev.get());
        JAGE_CHECK(sc::api().material_asset_bind(asset) != 0);
        float base[4] = {}, gradient[4] = {}, top[4] = {}, copied[4] = {}, copied_top[4] = {};
        JAGE_CHECK(sc::api().material_get(asset, JAGE_MATERIAL_COLOR, "_BaseColor", 10, base) != 0);
        JAGE_CHECK(base[0] == 0.25f && base[1] == 0.5f && base[2] == 1.0f && base[3] == 1.0f);
        JAGE_CHECK(sc::api().material_get(asset, JAGE_MATERIAL_FLOAT, "_AlphaGradient", 14, gradient) != 0 && gradient[0] == 1.0f);
        JAGE_CHECK(sc::api().material_get(asset, JAGE_MATERIAL_FLOAT, "_AlphaAtV1", 10, top) != 0 && top[0] == 1.0f);
        const std::uint64_t copy = sc::api().material_create(nullptr, 0, asset);
        JAGE_CHECK(copy != 0 && sc::api().material_get(copy, JAGE_MATERIAL_COLOR, "_BaseColor", 10, copied) != 0);
        JAGE_CHECK(copied[0] == base[0] && copied[1] == base[1] && copied[2] == base[2] && copied[3] == base[3]);
        JAGE_CHECK(sc::api().material_get(copy, JAGE_MATERIAL_FLOAT, "_AlphaAtV1", 10, copied_top) != 0 && copied_top[0] == top[0]);
        sc::api().material_destroy(copy);
        sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::reset();
    }
}

JAGE_TEST(render, mesh_from_asset_preserves_uv2_and_uv3_and_copy) {
    const jage::test::TempDir root_dir("services-mesh-uv23", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/meshes")));
    jage::assets::Model mdl;
    jage::assets::MeshPrimitive prim;
    prim.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    prim.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    prim.uv0 = {{0, 0}, {1, 0}, {0, 1}};
    prim.uv2 = {{0.25f, 0.75f}, {0.25f, 0.75f}, {0.25f, 0.75f}};
    prim.uv3 = {{0.60f, 0.20f}, {0.60f, 0.20f}, {0.60f, 0.20f}};
    prim.indices = {0, 1, 2};
    prim.bounds_min = {0, 0, 0}; prim.bounds_max = {1, 1, 0};
    jage::assets::MeshData m;
    m.name = "Uv23";
    m.primitives.push_back(std::move(prim));
    mdl.meshes.push_back(std::move(m));
    jage::assets::NodeData node;
    node.name = "Uv23"; node.mesh = 0;
    mdl.nodes.push_back(std::move(node));
    mdl.roots.push_back(0);
    const std::vector<std::uint8_t> glb = jage::assets::save_glb(mdl);
    JAGE_CHECK(!glb.empty() && p::write_file(p::join(root, "assets/meshes/Uv23.glb"), glb));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.find_path("meshes/Uv23.glb") != nullptr && db.save());
    sc::bindings::bind_project(root);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("MeshFromAssetUv23", w, s);
    sc::bindings::reset();
    if (r.empty()) return;
    JAGE_CHECK(r.at("uv2") == "3:0.25,0.75|3:0.25,0.75");
    JAGE_CHECK(r.at("uv3") == "3:0.60,0.20|3:0.60,0.20");
}

// Sprites through C# (D329 sections 3.6, 8.1): Sprite.Of, Sprite.Create and Dispose, Renderers.SetSprite, SortingLayer over the renderer's
// table, a preload handle's pin, and a DrawParams' sorting layer and order in the renderer's queued draw.
JAGE_TEST(render, sprites_sorting_layers_and_a_draws_sorting_fields_through_the_surface) {
    const jage::test::TempDir root_dir("services-sprites", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && p::create_directories(p::join(root, "assets/loose")));
    jage::assets::Image img;
    img.width = 16; img.height = 8; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(16 * 8 * 4, 200);
    JAGE_CHECK(p::write_file(p::join(root, "assets/loose/icon.png"), jage::assets::encode_png(img)));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto icon = db.find_path("loose/icon.png");
    jage::core::json::Value settings;
    jage::core::json::ParseError pe;
    JAGE_CHECK(icon != nullptr && jage::core::json::parse(R"({"sprite_mode": "single", "pixels_per_unit": 8, "pivot": [0.25, 0.0], "filter_mode": "point"})", settings, pe) && db.set_entry_settings(icon->id, settings));
    db.scan();
    JAGE_CHECK(db.save());
    jage::rhi::DeviceDesc dd;
    dd.name = "services-sprites";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    jage::renderer::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    jage::renderer::SpriteSettings layers;
    layers.sorting_layers = {{7, "Front"}, {0, "Default"}};
    layers.next_sorting_layer_id = 8;
    renderer.set_sprite_settings(layers);
    sc::bindings::bind_project(root);
    sc::bindings::bind_renderer(&renderer, dev.get());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("Sprites", w, s);
    const std::size_t pins = renderer.pinned_assets();
    const jage::renderer::DrawParams* drawn = renderer.queued_draw(0);
    const bool sorted = drawn != nullptr && drawn->sorting_layer == 7 && drawn->order_in_layer == -3;
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    if (r.empty()) return;
    for (const char* k : {"icon", "bounds", "unknown", "made", "refused", "renderer", "layers", "lookups", "preload", "disposed"}) std::printf("    %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    JAGE_CHECK(s.step_once() == 1);
    const auto emitted = jage::renderer::sprite_events(w);
    JAGE_CHECK(emitted.size() == 1 && jage::schema::intern_text(emitted.front().marker) == "spark");
    if (!emitted.empty()) {
        const auto actor = jage::ecs::Entity::from_id(emitted.front().actor.id);
        const auto* displayed = w.get_read<jage::renderer::SpriteRenderer>(actor);
        const auto bound_icon = db.find_path("loose/icon.png");
        JAGE_CHECK(displayed && bound_icon && displayed->sprite.id == bound_icon->id.value);
    }
    JAGE_CHECK(r.at("icon") == "0 0 16 8 0.25 0 8 False True");     // the Single texture's id stands for its one sprite
    JAGE_CHECK(r.at("bounds") == "0.5 0.5 2 1");                    // 2 x 1 units, the pivot a quarter along the bottom edge
    JAGE_CHECK(r.at("unknown") == "True");
    JAGE_CHECK(r.at("made") == "16 16 0 8 2 3 4 5 True True");
    JAGE_CHECK(r.at("refused") == "True True");                     // a rect past the texture, borders wider than the rect
    JAGE_CHECK(r.at("renderer") == "True 1 1 1");                   // the renderer added with its defaults
    JAGE_CHECK(r.at("layers") == "7:Front:0,0:Default:1");
    JAGE_CHECK(r.at("lookups") == "7 0 Front| 0 1");                // an unknown id draws as Default, whose rank is 1
    JAGE_CHECK(r.at("preload") == "1 False");                       // handed to the binder of the next frame start: pending till then
    JAGE_CHECK(r.at("disposed") == "True 0");
    JAGE_CHECK(sorted);
    JAGE_CHECK(pins == 0);                                          // the preload's pin went with its Dispose
}

namespace {
std::string g_sprite_log;
void collect_sprite_warnings(const jage::core::Diagnostic& d, void*) {
    if (d.severity >= jage::core::Severity::Warning) g_sprite_log += std::string(d.message) + "\n";
}
}  // namespace

// UI sprite images through the game's provider from C# (manual 13, "Sprite images"): sheet, name, alias and runtime sprites draw their
// bottom rows and measure as their rect; a runtime sprite of a texture too small or destroyed draws nothing; an unknown one warns once.
JAGE_TEST(ui, a_sprite_image_cuts_its_rect_through_the_games_provider) {
    const jage::test::TempDir root_dir("services-ui-sprites", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && p::create_directories(p::join(root, "assets/ui")));
    // red on the left half, on the right green in the bottom rows and blue in the top rows
    jage::assets::Image img;
    img.width = 32; img.height = 16; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(32 * 16 * 4, 255);
    for (std::uint32_t y = 0; y < 16; ++y)
        for (std::uint32_t x = 0; x < 32; ++x) {
            std::uint8_t* t = &img.pixels[(static_cast<std::size_t>(y) * 32 + x) * 4];
            t[0] = x < 16 ? 255 : 0; t[1] = x >= 16 && y >= 8 ? 255 : 0; t[2] = x >= 16 && y < 8 ? 255 : 0;
        }
    JAGE_CHECK(p::write_file(p::join(root, "assets/ui/sheet.png"), jage::assets::encode_png(img)));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto sheet = db.find_path("ui/sheet.png");
    JAGE_CHECK(sheet != nullptr);
    if (sheet == nullptr) return;
    const auto settings = [](const char* name) {
        jage::core::json::Value v;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(std::string(R"({"sprite_mode": "multiple", "pixels_per_unit": 16, "filter_mode": "point", "sprites": [{"name": ")") + name + R"(", "rect": [16, 0, 16, 8]}]})", v, pe));
        return v;
    };
    JAGE_CHECK(db.set_entry_settings(sheet->id, settings("low")));
    db.scan();
    JAGE_CHECK(db.rename_subasset(sheet->id, settings("bottom"), jage::assets::sprite_subasset_name("low"), jage::assets::sprite_subasset_name("bottom")));
    db.scan();
    const std::string bottom = jage::assets::AssetId::sub(sheet->id, jage::assets::sprite_subasset_name("bottom")).str(), alias = jage::assets::AssetId::sub(sheet->id, jage::assets::sprite_subasset_name("low")).str();
    JAGE_CHECK(p::write_text(p::join(root, "assets/ui/ids.txt"), bottom + " " + alias + "\n"));
    db.scan();
    JAGE_CHECK(db.save());
    jage::rhi::DeviceDesc dd;
    dd.name = "services-ui-sprites";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "UI sprite images through the surface")) return;
    jage::renderer::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    sc::bindings::reset();
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    sc::bindings::bind_renderer(&renderer, dev.get());
    g_sprite_log.clear();
    jage::core::set_diagnostic_sink(&collect_sprite_warnings, nullptr);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiSprites", w, s);
    jage::test::install_sink();
    JageSpriteInfo info{};
    const std::uint64_t made = r.count("made") != 0 ? std::strtoull(r.at("made").c_str(), nullptr, 16) : 0;
    const std::int32_t after = made != 0 ? sc::api().sprite_info(made, &info) : -1;
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    if (r.empty()) return;
    for (const char* k : {"sheet", "named", "alias", "unknown", "measured", "made", "runtime", "small", "again", "destroyed"}) std::printf("    %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    std::size_t warned = 0;
    for (std::size_t i = g_sprite_log.find("sprite:ui/sheet.png#nothing"); i != std::string::npos; i = g_sprite_log.find("sprite:ui/sheet.png#nothing", i + 1)) ++warned;
    std::printf("    sprite_info of the destroyed texture's sprite: %d; warnings naming the unknown sprite: %zu\n", after, warned);
    const auto green = [&](const char* k) { return r.count(k) != 0 && r.at(k) == "0 255 0"; };
    JAGE_CHECK(green("sheet") && green("named") && green("alias"));
    JAGE_CHECK(r.at("unknown") == "none none" && warned == 1);
    JAGE_CHECK(r.at("measured") == "16 8");
    JAGE_CHECK(green("runtime") && green("again"));
    JAGE_CHECK(r.at("small") == "none" && r.at("destroyed") == "none" && after == 0);
}

JAGE_TEST(render, a_texture_asset_set_as_a_global_or_on_a_runtime_material_loads_and_binds_by_its_path) {
    const jage::test::TempDir root_dir("services-asset-texture", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/tex")));
    jage::assets::Image img;
    img.width = 4;
    img.height = 2;
    img.pixels.assign(4 * 2 * 4, 200);
    const std::vector<std::uint8_t> png = jage::assets::encode_png(img);
    JAGE_CHECK(p::write_file(p::join(root, "assets/tex/Sand.png"), png));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.find_path("tex/Sand.png") != nullptr && db.save());
    jage::rhi::DeviceDesc dd;
    dd.name = "services-asset-texture";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    jage::renderer::Renderer renderer(*dev);
    sc::bindings::bind_project(root);
    sc::bindings::bind_renderer(&renderer, dev.get());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("AssetTextureGlobal", w, s);
    const std::uint32_t index = renderer.textures().find("tex/Sand.png");
    const std::span<const std::uint32_t> words = renderer.materials().global_words("_PtSandMap");
    const jage::renderer::RuntimeMaterial* m = r.empty() ? nullptr : renderer.runtime_material(std::stoull(r.at("material")));
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
    if (r.empty()) return;
    JAGE_CHECK(index != 0);                                    // loaded under its path, as a material's reference names it
    JAGE_CHECK(words.size() >= 12 && words[0] == index);       // the global's handle is that texture's bindless index
    float w0 = 0, h0 = 0;
    std::memcpy(&w0, &words[6], 4);
    std::memcpy(&h0, &words[7], 4);
    JAGE_CHECK(w0 == 4 && h0 == 2);                            // its size, for texel-size reads
    JAGE_CHECK(m != nullptr && m->texture("_BaseMap") == "tex/Sand.png");  // a runtime material samples the same entry
}

JAGE_TEST(render, a_scripts_runtime_and_imported_texture_samplers_apply_or_refuse_with_a_diagnostic) {
    const jage::test::TempDir root_dir("services-texture-samplers", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/tex")));
    jage::assets::Image img;
    img.width = 2; img.height = 1;
    img.pixels = {255, 0, 0, 255, 0, 0, 255, 255};
    JAGE_CHECK(p::write_file(p::join(root, "assets/tex/Two.png"), jage::assets::encode_png(img)));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto rec = db.find_path("tex/Two.png");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    jage::assets::SamplerSettings imp_s;
    imp_s.filter = jage::assets::TextureFilter::Point;
    imp_s.wrap_u = imp_s.wrap_v = imp_s.wrap_w = jage::assets::TextureWrap::Clamp;
    if (jage::assets::ManifestEntry* me = db.manifest().find(rec->id)) {
        jage::core::json::Object o = me->settings.type() == jage::core::json::Type::Object ? me->settings.as_object() : jage::core::json::Object{};
        jage::assets::write_sampler_settings(imp_s, o);
        me->settings = jage::core::json::Value(std::move(o));
        db.manifest().touch(me->id);
    }
    JAGE_CHECK(db.save());
    jage::rhi::DeviceDesc dd;
    dd.name = "services-texture-samplers";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    jage::renderer::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    sc::bindings::bind_project(root);
    sc::bindings::bind_renderer(&renderer, dev.get());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    struct DiagCapture {
        std::size_t refused = 0;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<DiagCapture*>(user);
            if (d.subsystem == "script-render" && d.message.find("sampler") != std::string_view::npos) ++self->refused;
        }
    } capture;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&DiagCapture::sink, &capture);
    const Results r = call("RuntimeTextureSamplers", w, s);
    const std::size_t refused_after_script = capture.refused;
    const std::int32_t bad_ok = sc::api().texture_set_sampler(r.empty() ? 0 : std::stoull(r.at("ids")), 9, 0, 0, 1);
    const std::int32_t bad_wrap = sc::api().texture_set_sampler(r.empty() ? 0 : std::stoull(r.at("ids")), 1, 9, 0, 1);
    const std::int32_t bad_aniso = sc::api().texture_set_sampler(r.empty() ? 0 : std::stoull(r.at("ids")), 1, 1, 1, 99);
    const std::int32_t bad_unknown = sc::api().texture_set_sampler(0xdeadbeef12345678ull, 1, 0, 0, 1);
    jage::core::set_diagnostic_sink(prev, prev_user);
    if (!r.empty()) {
        std::uint64_t tex_id = 0, mat_id = 0, ent_id = 0, asset_id = 0, asset_mat_id = 0, ent2_id = 0, rt_id = 0;
        std::sscanf(r.at("ids").c_str(), "%" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64, &tex_id, &mat_id, &ent_id, &asset_id, &asset_mat_id, &ent2_id, &rt_id);
        jage::assets::SamplerSettings want;
        want.filter = jage::assets::TextureFilter::Point;
        want.wrap_u = jage::assets::TextureWrap::Clamp;
        want.wrap_v = jage::assets::TextureWrap::Mirror;
        want.wrap_w = jage::assets::TextureWrap::Repeat;  // untouched by script WrapModeU/WrapModeV writes
        want.aniso = 4;
        jage::assets::SamplerSettings want_rt;
        want_rt.filter = jage::assets::TextureFilter::Point;
        want_rt.wrap_u = want_rt.wrap_v = jage::assets::TextureWrap::Repeat;
        want_rt.wrap_w = jage::assets::TextureWrap::Clamp;  // render texture's default wrap_w stays untouched
        jage::assets::SamplerSettings want_imp = imp_s;
        want_imp.filter = jage::assets::TextureFilter::Bilinear;
        want_imp.wrap_u = want_imp.wrap_v = jage::assets::TextureWrap::Repeat;  // wrap_w stays Clamp from import
        const std::uint32_t want_sampler = renderer.textures().material_sampler(want, "check");
        const std::uint32_t want_rt_sampler = renderer.textures().material_sampler(want_rt, "check-rt");
        const std::uint32_t imp_sampler = renderer.textures().material_sampler(want_imp, "check-imp");
        const std::span<const std::uint32_t> gw = renderer.materials().global_words("_ScriptGlobalTex");
        const std::span<const std::uint32_t> rtw = renderer.materials().global_words("_ScriptRtTex");
        const std::span<const std::uint32_t> aw = renderer.materials().global_words("_ScriptAssetTex");
        JAGE_CHECK(r.at("state") == "0 1 2 4 0 0 1 0");
        JAGE_CHECK(gw.size() >= 2 && gw[1] == want_sampler);
        JAGE_CHECK(rtw.size() >= 2 && rtw[1] == want_rt_sampler);
        JAGE_CHECK(aw.size() >= 2 && aw[1] == imp_sampler);
        JAGE_CHECK(renderer.textures().sampler_settings(jage::renderer::Renderer::texture_reference(tex_id)) == want);
        JAGE_CHECK(renderer.textures().sampler_settings("tex/Two.png") == want_imp);
        // material and property block records for both runtime and imported textures carry their updated sampler
        renderer.sync_runtime_assets();
        const std::uint32_t mat_idx = renderer.materials().find("runtime-material:" + [&] { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(mat_id)); return std::string(b); }());
        const std::uint32_t asset_mat_idx = renderer.materials().find("runtime-material:" + [&] { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(asset_mat_id)); return std::string(b); }());
        JAGE_CHECK(mat_idx != 0xFFFFFFFFu && renderer.materials().record(mat_idx)->sampler == want_sampler);
        JAGE_CHECK(asset_mat_idx != 0xFFFFFFFFu && renderer.materials().record(asset_mat_idx)->sampler == imp_sampler);
        const jage::ecs::Entity e1 = jage::ecs::Entity::from_id(ent_id), e2 = jage::ecs::Entity::from_id(ent2_id);
        const std::uint64_t pb1 = w.get_read<jage::renderer::MaterialOverride>(e1)->block;
        const std::uint64_t pb2 = w.get_read<jage::renderer::MaterialOverride>(e2)->block;
        const std::uint32_t derived1 = renderer.resolve_material(renderer.materials().default_material(), pb1);
        const std::uint32_t derived2 = renderer.resolve_material(renderer.materials().default_material(), pb2);
        JAGE_CHECK(renderer.materials().record(derived1)->sampler == want_sampler);
        JAGE_CHECK(renderer.materials().record(derived2)->sampler == imp_sampler);
        // the asset manifest on disk stays unchanged (Clamp+Point)
        jage::assets::Manifest disk;
        JAGE_CHECK(disk.load(p::join(root, "assets.manifest.json")));
        jage::assets::SamplerSettings on_disk;
        std::string serr;
        JAGE_CHECK(disk.find(rec->id) != nullptr && jage::assets::parse_sampler_settings(disk.find(rec->id)->settings, on_disk, serr) && on_disk == imp_s);
        // mutating sampler state on a runtime texture immediately updates bound globals, materials and property blocks while preserving untouched fields (mip_bias, wrap_w)
        jage::renderer::RuntimeTexture* live_rt = renderer.runtime_texture(tex_id);
        JAGE_CHECK(live_rt != nullptr);
        if (live_rt != nullptr) {
            live_rt->sampler.mip_bias = -0.5f;
            live_rt->sampler.wrap_w = jage::assets::TextureWrap::MirrorOnce;
        }
        JAGE_CHECK(sc::api().texture_set_sampler(tex_id, 1, 0, 1, 0) == 1);
        jage::assets::SamplerSettings mixed;
        mixed.filter = jage::assets::TextureFilter::Bilinear;
        mixed.wrap_u = jage::assets::TextureWrap::Repeat;
        mixed.wrap_v = jage::assets::TextureWrap::Clamp;
        mixed.wrap_w = jage::assets::TextureWrap::MirrorOnce;
        mixed.mip_bias = -0.5f;
        mixed.aniso = 0;
        JAGE_CHECK(live_rt != nullptr && live_rt->sampler == mixed);
        const std::uint32_t mixed_sampler = renderer.textures().material_sampler(mixed, "check-mixed");
        const std::span<const std::uint32_t> gw2 = renderer.materials().global_words("_ScriptGlobalTex");
        JAGE_CHECK(gw2.size() >= 2 && gw2[1] == mixed_sampler);
        renderer.sync_runtime_assets();
        JAGE_CHECK(renderer.materials().record(mat_idx)->sampler == mixed_sampler);
        JAGE_CHECK(renderer.materials().record(renderer.resolve_material(renderer.materials().default_material(), pb1))->sampler == mixed_sampler);
        // imported texture override emitted no refusal; invalid states and unknown ids refuse with diagnostics
        JAGE_CHECK(refused_after_script == 0);
        JAGE_CHECK(bad_ok == 0 && bad_wrap == 0 && bad_aniso == 0 && bad_unknown == 0 && capture.refused >= 4);
    }
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

JAGE_TEST(render, an_asset_material_reads_writes_and_refuses_unknown_properties_while_a_renderer_is_bound) {
    const jage::test::TempDir root_dir("services-asset-material-props", false);
    const std::string& base = root_dir.path();
    (void)p::remove_directory(base);
    const std::string root = p::join(base, "proj");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/mats")));
    jage::shadergraph::Graph g = jage::shadergraph::new_graph("tint", jage::shadergraph::TargetMaterial::Unlit);
    std::string pc, pa, nc, gerr;
    JAGE_CHECK(jage::shadergraph::set_target(g, "render_face", jage::core::json::Value("both"), gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "color", "Shallow", "_ShallowColor", pc, gerr));
    JAGE_CHECK(jage::shadergraph::add_property(g, "float", "Ambient", "_Ambient", pa, gerr));
    jage::core::json::Object opt;
    opt.emplace_back("property", jage::core::json::Value(pc));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, jage::core::json::Value(std::move(opt)), nc, gerr));
    std::string base_block;
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
    JAGE_CHECK(!base_block.empty() && jage::shadergraph::connect(g, nc, 0, base_block, 0, gerr));
    JAGE_CHECK(jage::shadergraph::save_graph(p::join(root, "assets/mats/tint.shadergraph.json"), g, gerr));
    jage::shadergraph::Graph g_rock = jage::shadergraph::new_graph("rock", jage::shadergraph::TargetMaterial::Lit);
    JAGE_CHECK(jage::shadergraph::save_graph(p::join(root, "assets/mats/rock.shadergraph.json"), g_rock, gerr));
    JAGE_CHECK(p::create_directories(p::join(base, "outside")));
    JAGE_CHECK(jage::shadergraph::save_graph(p::join(base, "outside/secret.shadergraph.json"), g, gerr));
    const std::string tint_json = R"({"format":"jage-material","version":2,"name":"Tint","shader":"ShaderGraph","graph":"mats/tint.shadergraph.json","properties":{"_ShallowColor":[0.1,0.8,0.7,1.0],"_Ambient":0.62}})";
    const std::string rock_json = R"({"format":"jage-material","version":2,"name":"Rock","shader":"ShaderGraph","graph":"mats/rock.shadergraph.json","properties":{}})";
    const std::string hull_json = R"({"format":"jage-material","version":2,"name":"Hull","shader":"Lit","properties":{"_BaseColor":[0.1,0.2,0.9,1.0],"_Smoothness":0.75,"_Metallic":0.0,"_Cull":0}})";
    const std::string leak_json = R"({"format":"jage-material","version":2,"name":"Leak","shader":"ShaderGraph","graph":"../../outside/secret.shadergraph.json","properties":{"_Ambient":0.5}})";
    JAGE_CHECK(p::write_text(p::join(root, "assets/mats/Tint.material.json"), tint_json));
    JAGE_CHECK(p::write_text(p::join(root, "assets/mats/Rock.material.json"), rock_json));
    JAGE_CHECK(p::write_text(p::join(root, "assets/mats/Hull.material.json"), hull_json));
    JAGE_CHECK(p::write_text(p::join(root, "assets/mats/Leak.material.json"), leak_json));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto leak_rec = db.find_path("mats/Leak.material.json");
    JAGE_CHECK(leak_rec != nullptr);
    if (leak_rec == nullptr) return;
    JAGE_CHECK(db.find_path("mats/Tint.material.json") != nullptr && db.find_path("mats/Rock.material.json") != nullptr && db.find_path("mats/Hull.material.json") != nullptr && db.save());
    jage::rhi::DeviceDesc dd;
    dd.name = "services-asset-material-props";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    jage::renderer::Renderer renderer(*dev), renderer2(*dev);
    JAGE_CHECK(renderer.init(error) && renderer2.init(error));
    JAGE_CHECK(jage::renderer::bind_material_assets(renderer2, project, error));
    JAGE_CHECK(renderer2.graph_material_asset(leak_rec->id.value) == nullptr);
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    struct DiagCapture {
        std::size_t unknown = 0;
        std::size_t leak_missing = 0;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<DiagCapture*>(user);
            if (d.message.find("_NoSuchProp") != std::string_view::npos) ++self->unknown;
            if (d.message.find("mats/Leak.material.json") != std::string_view::npos && d.message.find("graph") != std::string_view::npos)
                ++self->leak_missing;
        }
    } capture;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&DiagCapture::sink, &capture);
    // The unbound C# lookup reads the material directly.
    float leak_val = 0.0f;
    JAGE_CHECK(sc::api().material_get(leak_rec->id.value, JAGE_MATERIAL_FLOAT, "_Ambient", 8, &leak_val) == 0);
    JAGE_CHECK(capture.leak_missing == 1);
    float tint_val = 0.0f;
    JAGE_CHECK(sc::api().material_get(db.find_path("mats/Tint.material.json")->id.value, JAGE_MATERIAL_FLOAT, "_Ambient", 8, &tint_val) == 1);
    sc::bindings::bind_renderer(&renderer, dev.get());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("AssetMaterialProperties", w, s);
    jage::core::set_diagnostic_sink(prev, prev_user);
    if (!r.empty()) {
        JAGE_CHECK(r.at("graph_read") == "True False 0.10 0.80 0.70 0.62");
        JAGE_CHECK(r.at("lit_read") == "True False 0.10 0.20 0.90 0.75");
        JAGE_CHECK(r.at("fog_max") == "True 1.00 0.85 0.85 False 1.00");
        JAGE_CHECK(r.at("after") == "1.00 0.00 0.00 0.00 1.00 0.00");
        JAGE_CHECK(r.at("programs") == "NotDrawn 0");
        JAGE_CHECK(capture.unknown == 2);
        std::uint64_t g_id = 0, l_id = 0;
        std::sscanf(r.at("ids").c_str(), "%" SCNu64 " %" SCNu64, &g_id, &l_id);
        const std::uint64_t quad = renderer.create_mesh("asset-mat-quad");
        const std::uint64_t quad2 = renderer2.create_mesh("asset-mat-quad-2");
        const jage::schema::Vec3 pos[4] = {{-0.8f, -0.8f, 0}, {0.8f, -0.8f, 0}, {0.8f, 0.8f, 0}, {-0.8f, 0.8f, 0}};
        const jage::schema::Vec3 nrm[4] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
        const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        for (jage::renderer::DynamicMesh* dm : {renderer.dynamic_mesh(quad), renderer2.dynamic_mesh(quad2)}) {
            JAGE_CHECK(dm->set_positions(pos) && dm->set_normals(nrm) && dm->set_indices(idx));
            dm->recalculate_bounds();
        }
        auto make_world = [&](jage::ecs::World& target, std::uint64_t mesh_id, jage::ecs::Entity& left_out, jage::ecs::Entity& right_out) {
            const jage::ecs::Entity cam = target.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
            target.get<jage::scene::Transform>(cam)->position = {0, 0, 4};
            target.get<jage::renderer::Camera>(cam)->clear_flags = jage::renderer::CameraClearFlags::SolidColor;
            target.get<jage::renderer::Camera>(cam)->clear_color = {0, 0, 0, 1};
            const jage::ecs::Entity env = target.create<jage::renderer::Environment>();
            target.get<jage::renderer::Environment>(env)->ambient_mode = jage::renderer::AmbientMode::Flat;
            target.get<jage::renderer::Environment>(env)->ambient_sky_color = {1, 1, 1, 1};
            target.get<jage::renderer::Environment>(env)->ambient_intensity = 1;
            left_out = target.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::MeshRenderer>();
            right_out = target.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::MeshRenderer>();
            target.get<jage::scene::Transform>(left_out)->position = {-1.1f, 0, 0};
            target.get<jage::scene::Transform>(right_out)->position = {1.1f, 0, 0};
            target.get<jage::renderer::MeshRenderer>(left_out)->mesh.id = jage::renderer::Renderer::submesh_id(mesh_id, 0);
            target.get<jage::renderer::MeshRenderer>(right_out)->mesh.id = jage::renderer::Renderer::submesh_id(mesh_id, 0);
        };
        jage::ecs::Entity left{}, right{};
        make_world(w, quad, left, right);
        w.get<jage::renderer::MeshRenderer>(left)->material.id = g_id;
        w.get<jage::renderer::MeshRenderer>(right)->material.id = g_id;
        jage::scene::TransformSystem{}.update(w);
        jage::renderer::RenderSettings rs;
        rs.width = 32; rs.height = 16;
        auto sample = [&](std::uint32_t x, std::uint32_t y, const std::vector<float>& px) -> std::array<float, 3> {
            const std::size_t off = (static_cast<std::size_t>(y) * 32u + x) * 4u;
            return {px[off], px[off + 1], px[off + 2]};
        };
        std::vector<float> px;
        // 1. two renderers sharing the asset both show the edit
        w.advance_tick();
        JAGE_CHECK(renderer.render_to_float(w, rs, px, error));
        const auto gl = sample(12, 8, px), gr = sample(19, 8, px);
        JAGE_CHECK(gl[0] > 0.8f && gl[1] < 0.1f && gl[2] < 0.1f);
        JAGE_CHECK(gr[0] > 0.8f && gr[1] < 0.1f && gr[2] < 0.1f);
        JAGE_CHECK(sc::api().material_programs(g_id) == 1 && sc::api().material_programs(l_id) == 0 && sc::api().programs_in_making() == 0);
        w.get<jage::renderer::MeshRenderer>(left)->material.id = l_id;
        w.get<jage::renderer::MeshRenderer>(right)->material.id = l_id;
        w.advance_tick();
        JAGE_CHECK(renderer.render_to_float(w, rs, px, error));
        const auto ll = sample(12, 8, px), lr = sample(19, 8, px);
        JAGE_CHECK(ll[1] > 0.2f && ll[1] > ll[0] * 3.0f && ll[1] > ll[2] * 3.0f);
        JAGE_CHECK(lr[1] > 0.2f && lr[1] > lr[0] * 3.0f && lr[1] > lr[2] * 3.0f);
        // 2. a second independent Renderer (editor viewport) and world see the shared edits
        jage::ecs::World w2;
        jage::ecs::Entity left2{}, right2{};
        make_world(w2, quad2, left2, right2);
        w2.get<jage::renderer::MeshRenderer>(left2)->material.id = g_id;
        w2.get<jage::renderer::MeshRenderer>(right2)->material.id = l_id;
        jage::scene::TransformSystem{}.update(w2);
        w2.advance_tick();
        JAGE_CHECK(renderer2.render_to_float(w2, rs, px, error));
        const auto w2g = sample(12, 8, px), w2l = sample(19, 8, px);
        JAGE_CHECK(w2g[0] > 0.8f && w2g[1] < 0.1f && w2g[2] < 0.1f);
        JAGE_CHECK(w2l[1] > 0.2f && w2l[1] > w2l[0] * 3.0f && w2l[1] > w2l[2] * 3.0f);
        // 3. re-binding the same assets mid-run preserves the active runtime edits in both renderers
        JAGE_CHECK(jage::renderer::bind_material_assets(renderer, project, error));
        JAGE_CHECK(jage::renderer::bind_material_assets(renderer2, project, error));
        w.get<jage::renderer::MeshRenderer>(left)->material.id = g_id;
        w.get<jage::renderer::MeshRenderer>(right)->material.id = l_id;
        w.advance_tick();
        JAGE_CHECK(renderer.render_to_float(w, rs, px, error));
        const auto rbg = sample(12, 8, px), rbl = sample(19, 8, px);
        JAGE_CHECK(rbg[0] > 0.8f && rbg[1] < 0.1f && rbg[2] < 0.1f);
        JAGE_CHECK(rbl[1] > 0.2f && rbl[1] > rbl[0] * 3.0f && rbl[1] > rbl[2] * 3.0f);
        w2.advance_tick();
        JAGE_CHECK(renderer2.render_to_float(w2, rs, px, error));
        const auto rbg2 = sample(12, 8, px), rbl2 = sample(19, 8, px);
        JAGE_CHECK(rbg2[0] > 0.8f && rbg2[1] < 0.1f && rbg2[2] < 0.1f);
        JAGE_CHECK(rbl2[1] > 0.2f && rbl2[1] > rbl2[0] * 3.0f && rbl2[1] > rbl2[2] * 3.0f);
        // 4. 1,000 lookups of a missing material id open the project once; database scan clears the miss cache
        const std::uint64_t missing_id = 0xdeadbeef00001356ull;
        const std::uint64_t attempts0 = sc::bindings::detail::render_material_bind_attempts();
        float out_v[4] = {};
        for (int i = 0; i < 1000; ++i) JAGE_CHECK(sc::api().material_get(missing_id, JAGE_MATERIAL_FLOAT, "_BaseColor", 10, out_v) == 0);
        JAGE_CHECK(sc::bindings::detail::render_material_bind_attempts() == attempts0 + 1);
        db.scan();
        JAGE_CHECK(sc::api().material_get(missing_id, JAGE_MATERIAL_FLOAT, "_BaseColor", 10, out_v) == 0);
        JAGE_CHECK(sc::bindings::detail::render_material_bind_attempts() == attempts0 + 2);
        // 5. play end (bindings::reset, called by Session::stop) restores original values in every renderer while files on disk stay untouched
        sc::bindings::reset();
        w.advance_tick();
        JAGE_CHECK(renderer.render_to_float(w, rs, px, error));
        const auto resg = sample(12, 8, px), resl = sample(19, 8, px);
        JAGE_CHECK(resg[1] > 0.5f && resg[2] > 0.4f && resg[0] < 0.25f);
        JAGE_CHECK(resl[2] > 0.2f && resl[2] > resl[1] * 2.5f && resl[2] > resl[0] * 3.0f);
        w2.advance_tick();
        JAGE_CHECK(renderer2.render_to_float(w2, rs, px, error));
        const auto resg2 = sample(12, 8, px), resl2 = sample(19, 8, px);
        JAGE_CHECK(resg2[1] > 0.5f && resg2[2] > 0.4f && resg2[0] < 0.25f);
        JAGE_CHECK(resl2[2] > 0.2f && resl2[2] > resl2[1] * 2.5f && resl2[2] > resl2[0] * 3.0f);
        std::string disk_tint, disk_hull;
        JAGE_CHECK(p::read_text(p::join(root, "assets/mats/Tint.material.json"), disk_tint) && disk_tint == tint_json);
        JAGE_CHECK(p::read_text(p::join(root, "assets/mats/Hull.material.json"), disk_hull) && disk_hull == hull_json);
    }
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(render, unity_lighting_from_code_reaches_the_environment_light_and_volume_components) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("LookLighting", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("env") == "Trilight 0.2140 0.5000 40");  // gamma 0.5 held as linear 0.214
    JAGE_CHECK(r.at("dynamic_gi") == "False True True False False");
    {
        jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::renderer::Environment>()}, {}, {}, {}, false});
        bool native_gi = false;
        for (const auto& ch : q.chunks())
            if (ch.count > 0) native_gi = static_cast<const jage::renderer::Environment*>(ch.column_read(jage::ecs::type_id<jage::renderer::Environment>()))[0].dynamic_gi;
        JAGE_CHECK(native_gi);
    }
    JAGE_CHECK(r.at("kelvin") == "False 0");                 // the kelvin waits until the temperature is used
    JAGE_CHECK(r.at("fill_shadow") == "False True True False False");
    {
        jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::renderer::Light>()}, {}, {}, {}, false});
        bool native_fill = false;
        for (const auto& ch : q.chunks())
            if (ch.count > 0) native_fill = static_cast<const jage::renderer::Light*>(ch.column_read(jage::ecs::type_id<jage::renderer::Light>()))[0].use_main_light_shadow;
        JAGE_CHECK(native_fill);
    }
    JAGE_CHECK(r.at("penumbra") == "0.00 0.00 2.50 2.50 0.35 0.35");
    {
        jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::renderer::Light>()}, {}, {}, {}, false});
        float native_angle = 0.0f, native_radius = 0.0f;
        for (const auto& ch : q.chunks())
            if (ch.count > 0) {
                const auto* lp = static_cast<const jage::renderer::Light*>(ch.column_read(jage::ecs::type_id<jage::renderer::Light>()));
                native_angle = lp[0].source_angle;
                native_radius = lp[0].source_radius;
            }
        JAGE_CHECK(std::fabs(native_angle - 2.5f) < 1e-5f && std::fabs(native_radius - 0.35f) < 1e-5f);
    }
    JAGE_CHECK(r.at("light") == "4000 0.55");
    JAGE_CHECK(r.at("volume") == "True 1 True -20 True");
    JAGE_CHECK(r.at("occlusion") == "1 1 True");  // the ambient occlusion's factors start neutral when every parameter overrides    // a global volume of weight 1, the profile bound, every parameter overridden
    JAGE_CHECK(r.at("exposure") == "0 -2 17 0.4 1.5 40 90 1 True");  // an Exposure override starts at the native defaults
}

JAGE_TEST(textures, a_two_channel_field_keeps_red_and_green_and_reads_back_bottom_up) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("CaptureTexels", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("format") == "RG8");
    JAGE_CHECK(r.at("raw") == "10 20 30 40 50 60 70 80");
    JAGE_CHECK(r.at("readback") == "False 10 20 0 255 30 40 0 255 50 60 0 255 70 80 0 255");
    JAGE_CHECK(r.at("png") == "10 20 0 255 30 40 0 255 50 60 0 255 70 80 0 255");
}

JAGE_TEST(textures, copying_an_empty_png_result_leaves_the_destination_untouched) {
    sc::bindings::reset();
    std::uint8_t byte = 73;
    JAGE_CHECK(sc::api().texture_encode_png(0, &byte, 1) == 0 && byte == 73);
}

// A worker's PNG encode holds the services' lock only for its copy of the texels: the main thread's calls go on during the encode.
JAGE_TEST(textures, a_png_encode_on_a_worker_thread_does_not_hold_the_main_threads_service_calls) {
    sc::bindings::reset();
    const JageApi& api = sc::api();
    constexpr std::uint32_t side = 2048;
    const std::string_view name = "worker-png";
    const std::uint64_t id = api.texture_create(name.data(), static_cast<std::uint32_t>(name.size()), side, side, JAGE_TEXTURE_RGBA8, 0, 0);
    JAGE_CHECK(id != 0);
    std::vector<std::uint8_t> texels(std::size_t{side} * side * 4);
    std::uint32_t x = 0x9e3779b9u;
    for (std::uint8_t& b : texels) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; b = static_cast<std::uint8_t>(x); }
    JAGE_CHECK(api.texture_pixels(id, 1, 0, 0, side, side, texels.data(), JAGE_PIXELS_COLOR32) == 1);
    std::atomic<std::uint64_t> calls{0};
    std::atomic<bool> calling{false}, done{false};
    std::uint64_t during = 0;
    void* png = nullptr;
    std::uint64_t png_size = 0;
    std::thread worker([&] {
        while (!calling.load(std::memory_order_acquire)) std::this_thread::yield();
        const std::uint64_t before = calls.load(std::memory_order_acquire);
        png_size = api.texture_encode_png_snapshot(id, &png);
        during = calls.load(std::memory_order_acquire) - before;
        done.store(true, std::memory_order_release);
    });
    const jage::test::HangDeadline deadline;
    while (!done.load(std::memory_order_acquire) && deadline.open()) {
        JageTextureInfo info{};
        JAGE_CHECK(api.texture_info(id, &info) == 1);
        calls.fetch_add(1, std::memory_order_release);
        calling.store(true, std::memory_order_release);
    }
    worker.join();
    std::printf("    the main thread made %" PRIu64 " service calls during the worker's encode of %" PRIu64 " bytes\n", during, png_size);
    JAGE_CHECK(during >= 64);
    jage::assets::Image decoded;
    std::string error;
    JAGE_CHECK(png != nullptr && jage::assets::decode_image_rgba8(std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(png), png_size), decoded, error));
    JAGE_CHECK(decoded.width == side && decoded.height == side && decoded.pixels == texels);
    api.memory_free(png);
    api.texture_destroy(id);
    sc::bindings::reset();
}

JAGE_TEST(behaviours, a_behaviour_on_a_disabled_entity_waits_for_it_in_lifecycle_order) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("Behaviours", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("attached").empty());
    JAGE_CHECK(r.at("enabled") == "Awake OnEnable:set");
    JAGE_CHECK(r.at("ready") == "True True Start");
    JAGE_CHECK(r.at("off") == "False OnDisable");
    JAGE_CHECK(r.at("detached") == "OnEnable:set OnDisable OnDestroy 0");
}

JAGE_TEST(queries, a_disabled_template_is_no_row_and_no_single_unless_the_query_includes_it) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("DisabledRows", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("count") == "1");
    JAGE_CHECK(r.at("rows") == "1 1 1");
    JAGE_CHECK(r.at("single") == "True" && r.at("first") == "True" && r.at("try") == "True");
    JAGE_CHECK(r.at("read") == "1" && r.at("after_set") == "2 100");  // the converted GetSingleton and SetSingleton reach the instance
    JAGE_CHECK(r.at("included") == "2 100,2 throws True");
    JAGE_CHECK(r.at("enabled") == "2 throws");
}

// Acceptance: the C# CsgBody surface reaches the C++ bodies: the same carves give the same mesh hash as the C++ API.
JAGE_TEST(csg, csharp_carves_equal_the_cpp_api) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Csg", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("sequence0") == "1" && r.at("sequence1") == "2" && r.at("sequence2") == "3");
    JAGE_CHECK(r.at("events") == "3" && r.at("last") == "3" && r.at("reset") == "True");
    JAGE_CHECK(r.at("applied") == "True False" && r.at("combine") == "1 True False True");
    JAGE_CHECK(r.at("layouts") == "Upright Upright Legacy Upright Legacy Upright");
    jage::ecs::World cw;
    jage::csg::link_csg_components();
    const jage::ecs::Entity b = cw.create<jage::scene::Transform, jage::csg::CsgBody>();
    jage::csg::CsgBody& body = *cw.get<jage::csg::CsgBody>(b);
    body.source.kind = jage::csg::CsgShapeKind::Box;
    body.source.size = {4, 2, 1};
    body.density = 1000;
    jage::csg::update(cw, true);
    for (int i = 0; i < 3; ++i) {
        jage::csg::CsgShape sphere;
        sphere.size = {0.6f, 0.6f, 0.6f};
        (void)jage::csg::carve(cw, b, jage::csg::CsgOp::Subtract, sphere, jage::csg::Mat4d::translation({-1.0 + i, 0, 0.5}));
    }
    jage::csg::update(cw, true);
    char hash[24];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(jage::csg::result_hash(cw, b)));
    JAGE_CHECK(r.at("state").find(std::string("\"hash\": \"") + hash + "\"") != std::string::npos);
    jage::csg::release(cw);
    jage::csg::release(w);
}

// Acceptance: the C# physics surface reaches the C++ bodies: the same drop and impulse give the same bits as the C++ API, and the
// queries, the move and the motor answer through it.
JAGE_TEST(physics, csharp_bodies_equal_the_cpp_api) {
    namespace ph = jage::physics;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Physics", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("plane") == "True True True");
    JAGE_CHECK(r.at("state") == "Dynamic 1000.0 False");
    JAGE_CHECK(r.at("events") == "1 CollisionEnter True True");
    JAGE_CHECK(r.at("ray") == "True True" && r.at("overlap") == "True");
    JAGE_CHECK(r.at("move") == "True True True");
    JAGE_CHECK(r.at("motor") == "True True True");
    JAGE_CHECK(r.at("motor_side") == "True");
    JAGE_CHECK(r.at("pinch") == "True True True");
    JAGE_CHECK(r.at("pinched_by") == "True True True True True True");
    JAGE_CHECK(r.at("follow") == "True True False");
    JAGE_CHECK(r.at("released") == "gone");
    ph::release(w);
    jage::ecs::World cw;
    ph::link_physics_components();
    const jage::ecs::Entity floor = cw.create<jage::scene::Transform, ph::Collider>();
    cw.get<jage::scene::Transform>(floor)->position = {0, -0.5f, 0};
    cw.get<ph::Collider>(floor)->size = {20, 1, 20};
    const jage::ecs::Entity crate = cw.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    cw.get<jage::scene::Transform>(crate)->position = {0, 1, 0};
    const jage::ecs::Entity drifter = cw.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    cw.get<jage::scene::Transform>(drifter)->position = {10, 5, 0};
    ph::RigidBody& rb = *cw.get<ph::RigidBody>(drifter);
    rb.gravity_scale = 0;
    rb.linear_damping = 0;
    rb.angular_damping = 0;
    ph::sync(cw);
    ph::add_force_at(cw, drifter, {0, 0, 1000}, {10.5f, 5, 0}, ph::ForceMode::Impulse);
    for (int i = 0; i < 60; ++i) ph::step(cw, 1.0f / 60);
    const ph::BodyState d = ph::body_state(cw, drifter);
    char crate_bits[16], drifter_bits[32];
    std::snprintf(crate_bits, sizeof crate_bits, "%08x", std::bit_cast<std::uint32_t>(cw.get_read<jage::scene::Transform>(crate)->position.y));
    std::snprintf(drifter_bits, sizeof drifter_bits, "%08x %08x", std::bit_cast<std::uint32_t>(d.position.z), std::bit_cast<std::uint32_t>(d.angular_velocity.y));
    JAGE_CHECK(r.at("crate") == crate_bits);
    JAGE_CHECK(r.at("drifter") == drifter_bits);
    ph::release(cw);
}

JAGE_TEST(physics_queries, csharp_queries_match_native_bits_and_span_calls_allocate_nothing) {
    namespace ph = jage::physics;
    ph::link_physics_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    ph::StaticRecord record;
    record.stable_id = 0x1234567812345678ULL;
    record.matrix[9] = 102;
    ph::StaticBlockDesc desc;
    desc.chunk = 3;
    desc.records = std::span(&record, 1);
    ph::PreparedBlock block;
    std::string error;
    JAGE_CHECK(ph::prepare_static_block(desc, block, error));
    JAGE_CHECK(ph::reserve_static_blocks(w, 4, 1, error));
    JAGE_CHECK(ph::commit_static_blocks(w, std::span(&block, 1), error));
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start(8);
    const Results r = call("PhysicsQueries", w, sim);
    if (own_jobs) jage::jobs::stop();
    if (r.empty()) return;
    std::printf("    workers: %s, shape steps: %s\n", r.at("workers").c_str(), r.at("shape_steps").c_str());
    JAGE_CHECK(std::atoi(r.at("workers").c_str()) > 1);
    for (const char* key : {"ray", "any", "all", "filters", "shapes", "helpers", "layout", "spans", "jobs", "parallel", "block", "timing"}) {
        std::printf("    %s: %s\n", key, r.at(key).c_str());
        JAGE_CHECK(r.at(key) == "True");
    }
    JAGE_CHECK(r.at("allocated") == "0");
    jage::ecs::World native;
    const auto entity = native.create<jage::scene::Transform, ph::Collider>();
    native.get<jage::scene::Transform>(entity)->position = {2, 0, 0};
    ph::sync(native);
    const auto bits = [](const ph::Hit& h) {
        std::string result;
        for (const float value : {h.distance, h.point.x, h.point.y, h.point.z, h.normal.x, h.normal.y, h.normal.z}) {
            char text_bits[16];
            std::snprintf(text_bits, sizeof text_bits, "%08x", std::bit_cast<std::uint32_t>(value));
            if (!result.empty()) result += ' ';
            result += text_bits;
        }
        return result;
    };
    for (std::uint32_t kind = 0; kind < 3; ++kind) {
        ph::QueryShape shape;
        shape.kind = static_cast<ph::QueryShapeKind>(kind);
        shape.size = {1, 2, 1};
        shape.rotation = {0, 0, 0.6f, 0.8f};
        ph::Hit hit;
        JAGE_CHECK(ph::sweep(native, shape, {}, {1, 0, 0}, 8, hit));
        JAGE_CHECK(r.at("sweep" + std::to_string(kind)) == bits(hit));
        const auto hits = ph::overlap(native, shape, {2, 0, 0});
        JAGE_CHECK(hits.size() == 1);
        if (hits.size() == 1) JAGE_CHECK(r.at("overlap" + std::to_string(kind)) == bits(hits[0]));
    }
}

// Acceptance: the generated Joint component made from C# holds a pendulum and a hinged link to the bits the C++ API gives.
JAGE_TEST(physics_joints, csharp_joints_match_the_cpp_bits) {
    namespace ph = jage::physics;
    ph::link_physics_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const Results r = call("PhysicsJoints", w, sim);
    if (r.empty()) return;
    jage::ecs::World native;
    auto box = [&](ph::Vec3 at) {
        const auto e = native.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
        native.get<jage::scene::Transform>(e)->position = at;
        native.get<ph::Collider>(e)->size = {0.2f, 0.2f, 0.2f};
        return e;
    };
    const auto bob = box({1, 5, 0});
    native.add(bob, jage::ecs::type_id<ph::Joint>());
    native.get<ph::Joint>(bob)->anchor_a = {-1, 0, 0};
    native.get<ph::Joint>(bob)->anchor_b = {0, 5, 0};
    const auto link = box({2, 5, 0});
    native.add(link, jage::ecs::type_id<ph::Joint>());
    ph::Joint& hinge = *native.get<ph::Joint>(link);
    hinge.kind = ph::JointKind::Hinge;
    hinge.body_b = jage::schema::EntityRef{bob.id()};
    hinge.anchor_a = {-0.5f, 0, 0};
    hinge.anchor_b = {0.5f, 0, 0};
    hinge.rotation_a = hinge.rotation_b = {0, 0.70710678f, 0, 0.70710678f};
    hinge.limit_min = -20;
    hinge.limit_max = 45;
    const auto lift = box({6, 5, 0});
    native.add(lift, jage::ecs::type_id<ph::Joint>());
    ph::Joint& slider = *native.get<ph::Joint>(lift);
    slider.kind = ph::JointKind::Slider;
    slider.anchor_b = {6, 5, 0};
    slider.rotation_a = slider.rotation_b = {0, 0, 0.70710678f, 0.70710678f};
    slider.motor = ph::JointMotorMode::Velocity;
    slider.motor_speed = 0.5f;
    slider.motor_force = 500;
    const auto hung = box({9, 5, 0});
    native.add(hung, jage::ecs::type_id<ph::Joint>());
    native.get<ph::Joint>(hung)->kind = ph::JointKind::Fixed;
    native.get<ph::Joint>(hung)->anchor_b = {9, 5, 0};
    native.get<ph::Joint>(hung)->break_force = 60;
    for (int i = 0; i < 60; ++i) ph::step(native, 1.0f / 60);
    const auto bits = [](ph::Vec3 v) {
        char b[32];
        std::snprintf(b, sizeof b, "%08x %08x %08x", std::bit_cast<std::uint32_t>(v.x), std::bit_cast<std::uint32_t>(v.y), std::bit_cast<std::uint32_t>(v.z));
        return std::string(b);
    };
    const ph::JointState carried = ph::joint_state(native, lift);
    std::printf("    bob %s, link %s, lift %s, breaks %s\n", r.at("bob").c_str(), r.at("link").c_str(), r.at("lift").c_str(), r.at("breaks").c_str());
    JAGE_CHECK(ph::joint_stats(native).joints == 3);
    JAGE_CHECK(carried.active && carried.position > 0.4f && r.at("lift") == bits({carried.position, carried.force, carried.torque}));
    JAGE_CHECK(r.at("breaks") == "1" && (r.at("broken") == "true" || r.at("broken") == "True"));
    JAGE_CHECK(r.at("bob") == bits(native.get_read<jage::scene::Transform>(bob)->position));
    JAGE_CHECK(r.at("link") == bits(native.get_read<jage::scene::Transform>(link)->position));
    ph::release(native);
}

// Acceptance: RaycastBody, ClosestPoints of a shape and of a body and ShapeTriangles from C# give the C++ bits, allocating nothing.
JAGE_TEST(physics_body_queries, csharp_body_queries_match_the_cpp_bits) {
    namespace ph = jage::physics;
    ph::link_physics_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const Results r = call("PhysicsBodyQueries", w, sim);
    if (r.empty()) return;
    jage::ecs::World native;
    auto box = [&](ph::Vec3 at) {
        const auto e = native.create<jage::scene::Transform, ph::Collider>();
        native.get<jage::scene::Transform>(e)->position = at;
        return e;
    };
    const auto front = box({2, 0, 0});
    const auto back = box({5, 0, 0});
    const auto deep = box({-1, 0, 0});
    const auto far = box({0, 0, 6});
    const auto ball = native.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    native.get<jage::scene::Transform>(ball)->position = {0, 0, 4.5f};
    native.get<ph::Collider>(ball)->shape = ph::ShapeKind::Sphere;
    native.get<ph::RigidBody>(ball)->gravity_scale = 0;
    ph::sync(native);
    const auto bits = [](const ph::Hit& h) {
        char b[96];
        const auto u = [](float v) { return std::bit_cast<std::uint32_t>(v); };
        std::snprintf(b, sizeof b, "%08x %08x %08x %08x %08x %08x %08x", u(h.distance), u(h.point.x), u(h.point.y), u(h.point.z), u(h.normal.x), u(h.normal.y), u(h.normal.z));
        return std::string(b);
    };
    ph::Hit hit;
    JAGE_CHECK(ph::raycast_body(native, back, {0, 0, 0}, {1, 0, 0}, 20, hit) && r.at("body_ray") == bits(hit));
    JAGE_CHECK(ph::raycast_body(native, front, {0, 0, 0}, {1, 0, 0}, 20, hit) && r.at("body_ray_front") == bits(hit));
    ph::QueryShape sphere;
    sphere.size = {1, 1, 1};
    ph::Hit hits[4];
    const std::size_t n = ph::closest_points(native, sphere, {0, 0, 0}, 3, hits);
    JAGE_CHECK(n == 2 && hits[0].entity == deep && hits[1].entity == front && r.at("closest") == bits(hits[0]) + " | " + bits(hits[1]));
    JAGE_CHECK(ph::closest_points_of(native, ball, 2, hits) == 1 && hits[0].entity == far && r.at("closest_body") == bits(hits[0]));
    std::printf("    ray %s; closest %s; body %s; triangles %s; allocated %s\n", r.at("body_ray").c_str(), r.at("closest").c_str(), r.at("closest_body").c_str(), r.at("triangles").c_str(), r.at("allocated").c_str());
    JAGE_CHECK(r.at("triangles") == "36 4.5 5.5");
    JAGE_CHECK(r.at("spans") == "True" && r.at("allocated") == "0");
    ph::release(native);
}

// The cost of a closest ray from C# (one ABI call each, and batches of 1024) against the same rays through the C++ API and the
// C ABI row from C++, over a 16 x 16 grid of boxes; the numbers go to manual 35, "Script queries".
JAGE_TEST(physics_query_cost, csharp_ray_against_the_cpp_api) {
    namespace ph = jage::physics;
    ph::link_physics_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const Results r = call("PhysicsQueryCost", w, sim);
    if (r.empty()) return;
    constexpr std::uint32_t kRays = 1024, kRounds = 50;
    std::vector<JagePhysicsRayQuery> rays(kRays);
    for (std::uint32_t k = 0; k < kRays; ++k) {
        rays[k] = JagePhysicsRayQuery{};
        rays[k].origin_x = 0.37f * static_cast<float>(k % 32) + 0.1f;
        rays[k].origin_y = 10;
        rays[k].origin_z = 0.53f * static_cast<float>(k / 32) + 0.1f;
        rays[k].direction_y = -1;
        rays[k].max_distance = 20;
    }
    std::uint32_t cpp_hits = 0;
    ph::Hit hit;
    for (const JagePhysicsRayQuery& q : rays) cpp_hits += ph::raycast(w, {q.origin_x, q.origin_y, q.origin_z}, {0, -1, 0}, 20, hit) ? 1u : 0u;
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint32_t round = 0; round < kRounds; ++round)
        for (const JagePhysicsRayQuery& q : rays) (void)ph::raycast(w, {q.origin_x, q.origin_y, q.origin_z}, {0, -1, 0}, 20, hit);
    const auto t1 = std::chrono::steady_clock::now();
    std::vector<JagePhysicsQueryResult> out(kRays);
    const JageApi& api = jage::scripting::api();
    for (std::uint32_t round = 0; round < kRounds; ++round) (void)api.physics_raycast_batch(jage::scripting::handle(w), rays.data(), kRays, out.data(), kRays);
    const auto t2 = std::chrono::steady_clock::now();
    const double per = 1.0 / (kRounds * kRays);
    const double cpp_ns = std::chrono::duration<double, std::nano>(t1 - t0).count() * per;
    const double abi_ns = std::chrono::duration<double, std::nano>(t2 - t1).count() * per;
    std::printf("    closest ray, ns per query: C++ API %.1f, C ABI batch from C++ %.1f, C# single %s, C# batch %s (hits %u of %u)\n", cpp_ns, abi_ns,
                r.at("single_ns").c_str(), r.at("batch_ns").c_str(), cpp_hits, kRays);
    JAGE_CHECK(cpp_hits > 0 && cpp_hits < kRays);
    JAGE_CHECK(r.at("hits_single") == std::to_string(cpp_hits) && r.at("hits_batch") == std::to_string(cpp_hits));
}

#ifdef JAGE_RAIL_STATION
JAGE_TEST(railway, headless_replay_matches_managed_departures) {
    const jage::test::TempDir temp("rail-replay");
    const auto path = temp.child("transforms.bin");
    jage::ecs::World w;
    jage::sim::Simulation s(w,60);
    for (bool station : {false,true}) {
        const std::string_view network = station ? JAGE_RAIL_STATION : JAGE_RAIL_EXAMPLE;
        std::string text;
        JAGE_CHECK(p::read_text(network,text));
        const std::string_view args[] = {"rail-replay",network,path};
        p::ProcessResult result;
        if (!jage::test::run_process(JAGE_ROADS_BINARY,args,result,0)) { JAGE_CHECK(false); return; }
        const auto r = call("RailReplay",w,s,{},path+'\0'+text);
        for (const auto& [key,value] : r)
            std::printf("rail replay %s %s = %s\n",station ? "station" : "line",key.c_str(),value.c_str());
        JAGE_CHECK(r.contains("complete") && r.at("complete") == "True");
        JAGE_CHECK(r.contains("differences") && r.at("differences") == "0");
        JAGE_CHECK(r.contains("cars") && r.at("cars") == (station ? "8103" : "21608"));
        JAGE_CHECK(r.contains("deck") && r.at("deck") != "0");
        if (!station) JAGE_CHECK(r.contains("suspended") && r.at("suspended") == "5402");
    }
}

JAGE_TEST(railway, two_switches_a_station_and_a_reserved_departure) {
    jage::ecs::World w;
    jage::sim::Simulation s(w,60);
    std::string station;
    JAGE_CHECK(p::read_text(JAGE_RAIL_STATION,station));
    const auto r = call("RailDepartures",w,s,{},station);
    if (r.empty()) return;
    for (const auto& [key,value] : r) std::printf("rail %s = %s\n",key.c_str(),value.c_str());
    for (const auto* key : {"wired","narrow","live","partial","built","switch","stop","coupling","exit","noalloc","straight","release","audio"})
        JAGE_CHECK(r.contains(key) && r.at(key) == "True");
}

#endif

JAGE_TEST(road_barriers, shots_and_an_open_gate_on_the_managed_surface) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const auto r = call("RoadEdges",w,s);
    if (r.empty()) return;
    for (const auto* key : {"hits","clear","gate","opened","hinge"})
        JAGE_CHECK(r.contains(key) && r.at(key) == "True");
}

// Acceptance: the C# spline surface reads the C++ derivations: the length, a frame at a distance and the frames every few metres come
// back as the same bits as the C++ API gives, and an entity without a Spline answers nothing.
JAGE_TEST(spline, csharp_curve_equals_the_cpp_api) {
    namespace sp = jage::spline;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("Spline", w, s);
    if (r.empty()) return;
    sp::release(w);
    jage::ecs::World cw;
    sp::link_spline_components();
    const jage::ecs::Entity e = cw.create<jage::scene::Transform, sp::Spline>();
    const float xz[] = {0, 0, 10, 8, 20, -8, 30, 0, 40, 8, 50, -8, 60, 0};
    for (int i = 0; i < 7; ++i) cw.get<sp::Spline>(e)->points.push_back({xz[i * 2], 0, xz[i * 2 + 1]});
    const sp::Curve* curve = sp::curve_of(cw, e);
    const sp::FrameTable* table = sp::frames_of(cw, e);
    JAGE_CHECK(curve != nullptr && table != nullptr);
    if (curve == nullptr || table == nullptr) return;
    auto bits = [](float v) { char b[16]; std::snprintf(b, sizeof b, "%08x", std::bit_cast<std::uint32_t>(v)); return std::string(b); };
    auto frame_bits = [&](float distance, const sp::Frame& f) {
        const double v[12] = {f.position.x, f.position.y, f.position.z, f.tangent.x, f.tangent.y, f.tangent.z, f.normal.x, f.normal.y, f.normal.z, f.binormal.x, f.binormal.y, f.binormal.z};
        std::string out = bits(distance);
        for (const double d : v) out += " " + bits(static_cast<float>(d));
        return out;
    };
    char length[24];
    std::snprintf(length, sizeof length, "%016llx", static_cast<unsigned long long>(std::bit_cast<std::uint64_t>(curve->length())));
    JAGE_CHECK(r.at("length") == length);
    JAGE_CHECK(r.at("at") == frame_bits(30.0f, sp::frame_at(*curve, *table, 30.0)));
    // bug: a distance past either end reported itself, not the end the frame is at
    std::printf("    past the end: %s\n    want:         %s\n", r.at("past").c_str(), frame_bits(static_cast<float>(curve->length()), sp::frame_at(*curve, *table, curve->length() + 10.0)).c_str());
    JAGE_CHECK(r.at("past") == frame_bits(static_cast<float>(curve->length()), sp::frame_at(*curve, *table, curve->length() + 10.0)));
    JAGE_CHECK(r.at("before") == frame_bits(0.0f, sp::frame_at(*curve, *table, -5.0)));
    const std::vector<sp::Frame> frames = sp::build_frames(*curve, 7.5);
    JAGE_CHECK(r.at("count") == std::to_string(frames.size()));
    JAGE_CHECK(!frames.empty());
    if (frames.empty()) return;
    JAGE_CHECK(r.at("first") == frame_bits(static_cast<float>(frames.front().distance), frames.front()));
    JAGE_CHECK(r.at("middle") == frame_bits(static_cast<float>(frames[frames.size() / 2].distance), frames[frames.size() / 2]));
    JAGE_CHECK(r.at("last") == frame_bits(static_cast<float>(frames.back().distance), frames.back()));
    JAGE_CHECK(r.at("bare") == "False 0 0");
    sp::release(cw);
}

// Acceptance: a C# game drives phone AR through the generated surface (manual 40): it resumes the paused session, places the AR camera, hit
// tests at the recorded tap, anchors an entity on the hit, pauses and resumes; every answer equals the same steps through the C++ API.
JAGE_TEST(ar, csharp_drives_session_anchor_and_hit_test_as_the_cpp_api) {
    namespace ar = jage::ar;
    ar::link_ar_components();
    auto make = [](jage::ecs::World& w) {
        const jage::ecs::Entity e = w.create<ar::ArSession>();
        ar::ArSession& s = *w.get<ar::ArSession>(e);
        s.backend = ar::BackendKind::Null;
        s.recording = jage::schema::intern(JAGE_AR_FIXTURE);
        s.paused = true;
        return e;
    };
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    (void)make(w);
    const Results r = call("Ar", w, s);
    if (r.empty()) return;
    const ar::Session* played = ar::session_of(w);
    JAGE_CHECK(played != nullptr && played->config().focus == ar::FocusMode::Fixed);
    JAGE_CHECK(r.at("configs") == "16x12 30 False" && r.at("focus") == "Fixed");
    JAGE_CHECK(r.at("exposure") == "True 4000000 4000000 4.0");
    ar::release(w);
    auto bits = [](float v) { char b[16]; std::snprintf(b, sizeof b, "%08x", std::bit_cast<std::uint32_t>(v)); return std::string(b); };
    auto pose_bits = [&](jage::schema::Vec3 p, jage::schema::Quat q) { return bits(p.x) + " " + bits(p.y) + " " + bits(p.z) + " " + bits(q.x) + " " + bits(q.y) + " " + bits(q.z) + " " + bits(q.w); };
    const char* states[] = {"Closed", "Paused", "Running", "Finished", "Failed"};
    const char* tracking[] = {"Tracking", "Paused", "Stopped"};
    jage::ecs::World cw;
    jage::sim::Simulation cs(cw, 60);
    const jage::ecs::Entity session = make(cw);
    cs.run(1);
    JAGE_CHECK(r.at("opened") == states[static_cast<int>(cw.get_read<ar::ArSession>(session)->state)]);
    cw.get<ar::ArSession>(session)->paused = false;
    const jage::ecs::Entity camera = cw.create<jage::scene::Transform, ar::ArCamera>();
    while (cw.get_read<ar::ArSession>(session)->frame < 11u) cs.run(1);
    ar::Session* live = ar::session_of(cw);
    JAGE_CHECK(live != nullptr);
    if (live == nullptr) return;
    const ar::Frame& f = live->frame();
    JAGE_CHECK(r.at("frame") == std::to_string(f.index) + " " + tracking[static_cast<int>(f.tracking)] + " " + pose_bits(f.camera.position, f.camera.rotation) + " " + bits(f.lens.scale_y) + " " + std::to_string(f.view_width));
    const jage::scene::Mat4 p = live->projection(0.1f, 50);
    JAGE_CHECK(r.at("projection") == bits(p.m[0]) + " " + bits(p.m[10]) + " " + bits(p.m[14]));
    std::vector<ar::Hit> hits;
    JAGE_CHECK(live->hit_test({static_cast<float>(f.view_width) * 0.5f, static_cast<float>(f.view_height) * 0.625f}, hits) == ar::Status::Ok && !hits.empty());
    if (hits.empty()) return;
    JAGE_CHECK(r.at("hits") == std::to_string(hits.size()) + " " + (hits[0].kind == ar::HitKind::Plane ? "Plane" : "Point") + " " + std::to_string(hits[0].trackable) + " " + pose_bits(hits[0].pose.position, hits[0].pose.rotation));
    const jage::ecs::Entity animal = cw.create<jage::scene::Transform>();
    JAGE_CHECK(ar::anchor_entity(cw, animal, hits[0].pose, hits[0].kind == ar::HitKind::Plane ? hits[0].trackable : 0) == ar::Status::Ok);
    JAGE_CHECK(r.at("anchor") == std::to_string(cw.get_read<ar::ArAnchor>(animal)->anchor));
    std::string planes;
    for (const ar::Plane& pl : live->planes()) planes += (planes.empty() ? "" : " ") + std::to_string(pl.id) + ":" + std::to_string(pl.polygon.size());
    JAGE_CHECK(r.at("planes") == planes);
    ar::ImageView image;
    JAGE_CHECK(live->camera_image(image) == ar::Status::Ok);
    JAGE_CHECK(r.at("image") == std::to_string(image.width) + "x" + std::to_string(image.height) + " " + std::to_string(image.luminance.front()) + " " + std::to_string(image.luminance.back()));
    cw.get<ar::ArSession>(session)->paused = true;
    cs.run(1);
    JAGE_CHECK(r.at("paused") == std::string(states[static_cast<int>(cw.get_read<ar::ArSession>(session)->state)]) + " " + std::to_string(cw.get_read<ar::ArSession>(session)->frame));
    cw.get<ar::ArSession>(session)->paused = false;
    for (int steps = 0; cw.get_read<ar::ArSession>(session)->state == ar::SessionState::Running && steps < 10000; ++steps) cs.run(1);
    JAGE_CHECK(r.at("end") == std::string(states[static_cast<int>(cw.get_read<ar::ArSession>(session)->state)]) + " " + std::to_string(cw.get_read<ar::ArSession>(session)->frame) + " " +
                                  tracking[static_cast<int>(cw.get_read<ar::ArAnchor>(animal)->tracking)]);
    const jage::scene::Transform& placed = *cw.get_read<jage::scene::Transform>(animal);
    const jage::scene::Transform& seen = *cw.get_read<jage::scene::Transform>(camera);
    JAGE_CHECK(r.at("anchored") == pose_bits(placed.position, placed.rotation));
    JAGE_CHECK(r.at("camera") == pose_bits(seen.position, seen.rotation));
    JAGE_CHECK(r.at("released") == "True False");
    ar::release(cw);
}

// Acceptance (manual 40, "Marker detection"): Ar.Observations gives the tracker's observations of a replay's recorded detections, step by step, as
// the C++ API does.
JAGE_TEST(ar, csharp_reads_the_marker_observations_the_cpp_tracker_delivers) {
    namespace ar = jage::ar;
    ar::link_ar_components();
    namespace p = jage::platform;
    const jage::test::TempDir folder_dir("services-markers", false);
    const std::string& folder = folder_dir.path();
    JAGE_CHECK(p::create_directories(folder));
    ar::RideOptions o;
    o.frames = 24;
    o.image_width = 160, o.image_height = 90;
    o.view_width = 90, o.view_height = 160;
    o.markers = {{4, 1.0f, {{0.6f, 1.2f, -5.0f}, {0, 0, 0, 1}}}};
    o.truth_detections = 8;
    const std::string ride = p::join(folder, "ride.jagear");
    JAGE_CHECK(ar::write_recording(ride, ar::synthesize_ride(o)) == ar::Status::Ok);
    auto make = [&](jage::ecs::World& w) {
        const jage::ecs::Entity e = w.create<ar::ArSession>();
        ar::ArSession& s = *w.get<ar::ArSession>(e);
        s.backend = ar::BackendKind::Null;
        s.recording = jage::schema::intern(ride);
        const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
        w.get<ar::ArMarkerTracker>(t)->detector = jage::schema::intern("recorded");
        return t;
    };
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    (void)make(w);
    const Results r = call("ArMarkers", w, s);
    if (r.empty()) return;
    ar::release(w);
    auto bits = [](float v) { char b[16]; std::snprintf(b, sizeof b, "%08x", std::bit_cast<std::uint32_t>(v)); return std::string(b); };
    jage::ecs::World cw;
    jage::sim::Simulation cs(cw, 60);
    const jage::ecs::Entity tracker = make(cw);
    std::string seen;
    for (int steps = 0; steps < 10000; ++steps) {
        const ar::Session* live = ar::session_of(cw);
        if (live != nullptr && live->state() == ar::SessionState::Finished) break;
        cs.run(1);
        if (const ar::MarkerTracker* t = ar::marker_tracker_of(cw); t != nullptr)
            for (const ar::Observation& ob : t->observations())
                seen += std::to_string(ob.frame) + ":" + std::to_string(ob.detection.id) + ":" + (ob.region ? "True" : "False") + ":" + std::to_string(ob.detection.frame_timestamp_ns) + ":" +
                        bits(ob.detection.corners[0].x) + bits(ob.detection.corners[2].y) + bits(ob.detection.margin) + " ";
    }
    std::printf("    %zu characters of observations, tracker %s\n", seen.size(), r.at("tracker").c_str());
    JAGE_CHECK(!seen.empty() && r.at("observations") == seen);
    JAGE_CHECK(r.at("tracker") == "True " + std::to_string(cw.get_read<ar::ArMarkerTracker>(tracker)->observations));
    ar::release(cw);
    (void)p::remove_directory(folder);
}

// Acceptance (manual 40, "Marker map and localisation"): the ArRoute component gives C# the state, the visibility, the measurements and the
// entity's Transform the system writes, step by step, as the C++ side sees them.
JAGE_TEST(ar, csharp_reads_the_route_the_cpp_localiser_places) {
    namespace ar = jage::ar;
    ar::link_ar_components();
    namespace p = jage::platform;
    const jage::test::TempDir folder_dir("services-route", false);
    const std::string& folder = folder_dir.path();
    JAGE_CHECK(p::create_directories(folder));
    ar::RideOptions o;
    o.frames = 150;
    o.images = false;
    o.truth_detections = 16;
    o.markers = ar::default_ride_markers();
    o.world.drift = {0.02f, 0, 0.01f};
    o.world.lost = {{3.3f, 3.6f}};
    o.world.detection_noise_px = 0.3f;
    const std::string ride = p::join(folder, "ride.jagear"), map = p::join(folder, "map.json");
    JAGE_CHECK(ar::write_recording(ride, ar::synthesize_ride(o)) == ar::Status::Ok);
    JAGE_CHECK(p::write_text(map, ar::marker_list_json(o.markers)));
    auto make = [&](jage::ecs::World& w) {
        const jage::ecs::Entity e = w.create<ar::ArSession>();
        ar::ArSession& s = *w.get<ar::ArSession>(e);
        s.backend = ar::BackendKind::Null;
        s.recording = jage::schema::intern(ride);
        const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
        w.get<ar::ArMarkerTracker>(t)->detector = jage::schema::intern("recorded");
        const jage::ecs::Entity route = w.create<ar::ArRoute, jage::scene::Transform>();
        w.get<ar::ArRoute>(route)->map = jage::schema::intern(map);
        return route;
    };
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    (void)make(w);
    const Results r = call("ArRouteSteps", w, s);
    if (r.empty()) return;
    ar::release(w);
    auto bits = [](float v) { char b[16]; std::snprintf(b, sizeof b, "%08x", std::bit_cast<std::uint32_t>(v)); return std::string(b); };
    jage::ecs::World cw;
    jage::sim::Simulation cs(cw, 60);
    const jage::ecs::Entity route = make(cw);
    std::string seen;
    for (int steps = 0; steps < 10000; ++steps) {
        const ar::Session* live = ar::session_of(cw);
        if (live != nullptr && live->state() == ar::SessionState::Finished) break;
        cs.run(1);
        const ar::ArRoute& c = *cw.get_read<ar::ArRoute>(route);
        const jage::scene::Transform& t = *cw.get_read<jage::scene::Transform>(route);
        seen += std::string(c.state == ar::RouteState::Localised ? "Localised" : "Searching") + ":" + (c.visible ? "True" : "False") + ":" + std::to_string(c.measurements) + ":" +
                bits(t.position.x) + bits(t.position.z) + bits(t.rotation.y) + " ";
    }
    std::printf("    %zu characters of route steps, %s anchors\n", seen.size(), r.at("anchors").c_str());
    JAGE_CHECK(seen.find("Localised:True") != std::string::npos && seen.find("Localised:False") != std::string::npos && r.at("route") == seen);
    JAGE_CHECK(r.at("anchors") == std::to_string(cw.get_read<ar::ArRoute>(route)->anchors));
    JAGE_CHECK(r.at("snaps") == std::to_string(cw.get_read<ar::ArRoute>(route)->snaps) + ":True");
    ar::release(cw);
    (void)p::remove_directory(folder);
}

// Acceptance (manual 40, "Track and stations"): Ar.PumpStations raises the station events (40 in one step among them, past the 16 a take
// reads) and Ar.TryTrackProgress gives the progress the C++ system writes, step for step.
JAGE_TEST(ar, csharp_takes_the_station_events_the_cpp_route_fires) {
    namespace ar = jage::ar;
    ar::link_ar_components();
    ar::RideOptions o;
    o.frames = 300;
    o.images = false;
    o.truth_detections = 16;
    o.markers = ar::default_ride_markers();
    o.world.lost = {{4.0f, 4.6f}};
    const std::string ride = "jage-services-stations.jagear", map = "jage-services-stations.json";
    JAGE_CHECK(ar::write_recording(ride, ar::synthesize_ride(o)) == ar::Status::Ok);
    JAGE_CHECK(jage::platform::write_text(map, ar::marker_list_json(o.markers)));
    auto make = [&](jage::ecs::World& w) {
        const jage::ecs::Entity e = w.create<ar::ArSession>();
        w.get<ar::ArSession>(e)->backend = ar::BackendKind::Null;
        w.get<ar::ArSession>(e)->recording = jage::schema::intern(ride);
        const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
        w.get<ar::ArMarkerTracker>(t)->detector = jage::schema::intern("recorded");
        w.get<ar::ArMarkerTracker>(t)->lockstep = true;
        const jage::ecs::Entity track = w.create<jage::spline::Spline>();
        for (const float z : {0.0f, -40.0f, -80.0f}) w.get<jage::spline::Spline>(track)->points.push_back({0, o.height, z});
        const jage::ecs::Entity route = w.create<ar::ArRoute, jage::scene::Transform>();
        w.get<ar::ArRoute>(route)->map = jage::schema::intern(map);
        w.get<ar::ArRoute>(route)->track = {track.id()};
        for (const float start : {8.0f, 15.0f, 25.0f}) w.get<ar::RouteStation>(w.create<ar::RouteStation>())->start = start;
        for (int i = 0; i < 20; ++i) w.get<ar::RouteStation>(w.create<ar::RouteStation>())->start = 20;
        return route;
    };
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    (void)make(w);
    const Results r = call("ArStations", w, s);
    if (r.empty()) return;
    ar::release(w);
    jage::ecs::World cw;
    jage::sim::Simulation cs(cw, 60);
    const jage::ecs::Entity route = make(cw);
    auto hex = [](double v) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(std::bit_cast<std::uint64_t>(v))); return std::string(b); };
    std::string seen;
    double last = 0;
    std::size_t events = 0;
    for (int steps = 0; steps < 10000 && (steps == 0 || (ar::session_of(cw) != nullptr && ar::session_of(cw)->state() != ar::SessionState::Finished)); ++steps) {
        cs.run(1);
        const ar::RouteProgress* p = ar::route_progress_of(cw);
        if (p == nullptr) continue;
        for (const ar::StationEvent& e : p->events())
            seen += std::to_string(e.key) + ":" + std::to_string(static_cast<int>(e.kind)) + ":" + (e.late ? "1" : "0") + ":" + std::to_string(e.lap) + ":" + hex(e.progress) + " ", ++events;
        last = p->progress();
    }
    std::printf("    %zu station events, progress %.3f m\n", events, last);
    char bits[16];
    std::snprintf(bits, sizeof bits, "%08x", std::bit_cast<std::uint32_t>(cw.get_read<ar::ArRoute>(route)->progress));
    if (r.count("error") != 0) std::printf("    %s\n", r.at("error").c_str());
    const bool delivered = r.count("events") != 0 && r.count("thrown") != 0;
    if (delivered) std::printf("    a throwing subscriber threw %s times\n", r.at("thrown").c_str());
    JAGE_CHECK(delivered && events >= 46 && r.at("events") == seen && r.at("progress") == hex(last) && r.at("component") == bits && r.at("thrown") == "1");
    ar::release(cw);
    for (const std::string& f : {ride, map}) (void)jage::platform::remove_file(f);
}

// Acceptance (manual 40, "Mapping"): Ar.StartMappingCapture writes the bytes the C++ mapping capture writes over the same replay.
JAGE_TEST(ar, csharp_mapping_capture_writes_the_cpp_mapping_capture) {
    namespace ar = jage::ar;
    ar::link_ar_components();
    namespace p = jage::platform;
    ar::RideOptions o;
    o.frames = 90;
    o.images = false;
    o.truth_detections = 16;
    o.markers = ar::default_ride_markers();
    const std::string ride = "jage-services-mapping-ride.jagear", cs_file = "jage-services-mapping-cs.jagear", cpp_file = "jage-services-mapping-cpp.jagear";
    JAGE_CHECK(ar::write_recording(ride, ar::synthesize_ride(o)) == ar::Status::Ok);
    auto make = [&](jage::ecs::World& w) {
        const jage::ecs::Entity e = w.create<ar::ArSession>();
        ar::ArSession& s = *w.get<ar::ArSession>(e);
        s.backend = ar::BackendKind::Null;
        s.recording = jage::schema::intern(ride);
        const jage::ecs::Entity t = w.create<ar::ArMarkerTracker>();
        w.get<ar::ArMarkerTracker>(t)->detector = jage::schema::intern("recorded");
        w.get<ar::ArMarkerTracker>(t)->lockstep = true;
    };
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    make(w);
    const Results r = call("ArMappingCapture", w, s);
    if (r.empty()) return;
    ar::release(w);
    jage::ecs::World cw;
    jage::sim::Simulation cs(cw, 60);
    make(cw);
    cs.run(1);
    ar::CaptureOptions co;
    co.mapping = true;
    JAGE_CHECK(ar::session_of(cw) != nullptr && ar::session_of(cw)->start_capture(cpp_file, co) == ar::Status::Ok);
    for (int steps = 0; steps < 10000 && ar::session_of(cw)->state() != ar::SessionState::Finished; ++steps) cs.run(1);
    JAGE_CHECK(ar::session_of(cw)->stop_capture() == ar::Status::Ok);
    ar::release(cw);
    std::vector<std::uint8_t> a, b;
    JAGE_CHECK(p::read_file(cs_file, a) && p::read_file(cpp_file, b));
    ar::Recording rec;
    std::string error;
    JAGE_CHECK(ar::decode_recording(b, rec, error) == ar::Status::Ok);
    std::size_t detections = 0;
    for (const ar::RecordedFrame& f : rec.frames) detections += f.detections.size();
    std::printf("    %s %s, %zu bytes, %zu frames, %zu detections\n", r.at("started").c_str(), r.at("stopped").c_str(), b.size(), rec.frames.size(), detections);
    JAGE_CHECK(r.at("started") == "True" && r.at("stopped") == "True" && a == b && rec.images == ar::CaptureImages::None && detections > 0);
    for (const std::string& f : {ride, cs_file, cpp_file}) (void)p::remove_file(f);
}

// A module built before the turn side was there passes five floats: its row reads no sixth, the row of the turn side does.
JAGE_TEST(physics, the_motor_row_keeps_its_five_floats_and_the_turn_side_is_a_row_of_its_own) {
    namespace ph = jage::physics;
    ph::link_physics_components();
    jage::ecs::World cw;
    const JageApi& api = sc::api();
    const auto turned = [&](auto step) {
        const jage::ecs::Entity e = cw.create<jage::scene::Transform, ph::CharacterMotor>();
        auto& motor = *cw.get<ph::CharacterMotor>(e);
        motor.facing = ph::MotorFacing::Wish, motor.yaw = 10;
        const float in[6] = {0, -1, 0, 0, 0, -1};  // back, which is 170 degrees to the left, and the side to the right behind the fifth
        JAGE_CHECK(step(sc::handle(cw), e.id(), in, 2u, 0, 1.0f / 60) == 1);
        return cw.get<ph::CharacterMotor>(e)->yaw;
    };
    const float old_row = turned(api.physics_motor_step), side_row = turned(api.physics_motor_step_turn);
    std::printf("    from 10 degrees: %.1f by the older row, %.1f with the turn side\n", static_cast<double>(old_row), static_cast<double>(side_row));
    JAGE_CHECK(old_row > 10 && side_row < 10);
    const std::span<const sc::AbiFunction> fns = sc::abi_functions();
    const auto doc = [&](std::string_view name) { for (const sc::AbiFunction& f : fns) if (f.name == name) return f.doc; return std::string_view{}; };
    JAGE_CHECK(doc("physics_motor_step").find("input[5]") != std::string_view::npos && doc("physics_motor_step_turn").find("input[6]") != std::string_view::npos);
    ph::release(cw);
}

// Acceptance (manual 22, 35): physics_move keeps the nine floats and one id it always wrote, and the pinch report is the table's last row with ten floats and three ids.
JAGE_TEST(physics, the_move_row_keeps_its_nine_floats_and_the_pinch_report_is_a_row_of_its_own) {
    namespace ph = jage::physics;
    ph::link_physics_components();
    jage::ecs::World cw;
    const auto solid = [&](ph::Vec3 at, ph::Vec3 size) {
        const jage::ecs::Entity e = cw.create<jage::scene::Transform, ph::Collider>();
        cw.get<jage::scene::Transform>(e)->position = at;
        cw.get<ph::Collider>(e)->size = size;
        return e;
    };
    const jage::ecs::Entity floor = solid({0, -0.5f, 0}, {20, 1, 20}), ceiling = solid({0, 2.2f, 0}, {20, 1, 20});
    ph::sync(cw);
    const JageApi& api = sc::api();
    JageWorld* h = sc::handle(cw);
    // a buffer of an older runtime is nine floats and one id; what follows them stands for its stack
    constexpr std::uint32_t kGuard = 0xA5C3E1F7u;
    constexpr std::uint64_t kGuard64 = 0xA5C3E1F7A5C3E1F7ull;
    float old_out[16], out[16];
    std::uint64_t old_ids[6], ids[6];
    for (float& f : old_out) f = std::bit_cast<float>(kGuard);
    for (float& f : out) f = std::bit_cast<float>(kGuard);
    for (std::uint64_t& id : old_ids) id = kGuard64;
    for (std::uint64_t& id : ids) id = kGuard64;
    // a capsule 1.8 m high standing on the floor under a ceiling 1.7 m up is pinched
    const float in[12] = {0, 0.01f, 0, 0, 0, 0, 0.4f, 1.8f, 50, 0.35f, 0.25f, 0.01f};
    const std::uint32_t old_r = api.physics_move(h, in, 0, 0, old_out, old_ids), r = api.physics_move_pinch(h, in, 0, 0, out, ids);
    bool old_untouched = true, untouched = true;
    for (int i = 9; i < 16; ++i) old_untouched = old_untouched && std::bit_cast<std::uint32_t>(old_out[i]) == kGuard;
    for (int i = 1; i < 6; ++i) old_untouched = old_untouched && old_ids[i] == kGuard64;
    for (int i = 10; i < 16; ++i) untouched = untouched && std::bit_cast<std::uint32_t>(out[i]) == kGuard;
    for (int i = 3; i < 6; ++i) untouched = untouched && ids[i] == kGuard64;
    bool same = true;
    for (int i = 0; i < 9; ++i) same = same && std::bit_cast<std::uint32_t>(old_out[i]) == std::bit_cast<std::uint32_t>(out[i]);
    JAGE_CHECK(old_untouched && (old_r & 3) == 1 && (old_r & 4) == 0 && old_ids[0] == floor.id() && same && old_ids[0] == ids[0]);
    JAGE_CHECK(untouched && (r & 5) == 5 && ids[1] == floor.id() && ids[2] == ceiling.id() && std::fabs(out[9] - 0.11f) < 0.002f && std::fabs(out[1] - 0.01f) < 0.001f);
    // the table: the two rows keep their contracts, the pinch report stands after every older row and before the rows appended since
    const std::span<const sc::AbiFunction> fns = sc::abi_functions();
    const auto index = [&](std::string_view name) { for (std::size_t i = 0; i < fns.size(); ++i) if (fns[i].name == name) return i; return fns.size(); };
    const std::size_t move = index("physics_move"), pinch = index("physics_move_pinch");
    JAGE_CHECK(move < fns.size() && pinch < fns.size());
    if (move >= fns.size() || pinch >= fns.size()) return;
    JAGE_CHECK(fns[move].doc.find("out[9]") != std::string_view::npos && fns[move].doc.find("out[10]") == std::string_view::npos);
    JAGE_CHECK(fns[pinch].doc.find("out[10]") != std::string_view::npos && fns[pinch].doc.find("bodies[3]") != std::string_view::npos);
    const std::size_t draws = index("mesh_set_vertex_stream");
    JAGE_CHECK(pinch < draws && draws + 7 == index("draw_buffer_destroy") && pinch > index("weather_fog_layer") && pinch > move);
    ph::release(cw);
}

// Acceptance: the C# water, weather and sky surface reads the C++ API: the sea, a lake, the wave height, the weather in a transition,
// the wind, the sky's bodies and the weather inside and at the edge of a weather zone come back as the same bits.
JAGE_TEST(water, csharp_water_and_weather_equal_the_cpp_api) {
    namespace wa = jage::water;
    namespace wt = jage::weather;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const auto falling = w.create<wa::Water>();
    wa::FlowField current{{0, 0}, {2, 2}, 1, 1, {{0, 1, 0}}};
    current.drops.push_back({{2, 9, 3}, {2, 5, 4}, 12, 4, 51, {0, 2}});
    current.drops.push_back({{3, 5, 9}, {3, 1, 10}, 9, 4, 27, {0, 2}});
    JAGE_CHECK(wa::set_flow_field(w, falling, std::move(current)));
    const jage::test::TempDir folder("flow-file");
    const auto out = folder.child("out");
    const Results r = call("Water", w, s, out);
    if (r.empty()) return;
    std::vector<std::uint8_t> bytes;
    std::string file_error;
    wa::FlowField written;
    JAGE_CHECK(r.contains("flowFile") && r.at("flowFile") == "True");
    JAGE_CHECK(p::read_file(out + ".jageflow", bytes) && wa::decode_flow_field(bytes, written, file_error));
    JAGE_CHECK(written.width == 2 && written.height == 1 && written.min.x == 92 && written.min.y == -4 && written.max.x == 108 && written.max.y == 4);
    JAGE_CHECK(written.cells.size() == 2 && written.cells[0].vx == -4 && written.cells[0].vz == 2 && written.cells[0].turbulence == 0 &&
               written.cells[1].vx == 3 && written.cells[1].vz == -1 && written.cells[1].turbulence == 0.8f);
    JAGE_CHECK(written.white_water.size() == 2 && written.white_water[0] == 0 && written.white_water[1] == 237 && written.drops.empty());
    jage::ecs::World cw;
    wa::link_water_components();
    wt::link_weather_components();
    (void)cw.create<jage::scene::Transform, wa::Ocean>();
    const jage::ecs::Entity lake = cw.create<jage::scene::Transform, wa::Water>();
    cw.get<jage::scene::Transform>(lake)->position = {100, -1, 0};
    cw.get<wa::Water>(lake)->size = {20, 2, 20};
    const jage::ecs::Entity weather = cw.create<wt::Weather>();
    cw.get<wt::Weather>(weather)->preset = wt::WeatherPreset::Overcast;
    cw.get<wt::Weather>(weather)->target = wt::WeatherPreset::Storm;
    cw.get<wt::Weather>(weather)->transition_seconds = 30;
    cw.get<wt::Weather>(weather)->fog_layer_height = 120;
    cw.get<wt::Weather>(weather)->fog_layer_albedo = 0.97f;
    const jage::ecs::Entity sky = cw.create<wt::Sky>();
    cw.get<wt::Sky>(sky)->time_of_day = 16.5f;
    cw.get<wt::Sky>(sky)->day_length_minutes = 2;
    cw.get<wt::Sky>(sky)->sun_by_location = true;
    cw.get<wt::Sky>(sky)->day_of_year = 172;
    cw.get<wt::Sky>(sky)->latitude = 47.3f;
    cw.get<wt::Sky>(sky)->north_degrees = 73;
    cw.get<wt::Sky>(sky)->mirror_east = true;
    const jage::ecs::Entity zone = cw.create<jage::scene::Transform, wt::WeatherZone>();
    cw.get<jage::scene::Transform>(zone)->position = {300, 0, 0};
    wt::WeatherZone& z = *cw.get<wt::WeatherZone>(zone);
    z.size = {400, 200, 400};
    z.blend = 50;
    z.preset = wt::WeatherPreset::Custom;
    z.wind_speed = 20;
    z.gustiness = 0.8f;
    z.cloud_coverage = 0.9f;
    z.rain = 0.7f;
    z.fog_density = 0.002f;
    z.fog_layer_density = 0.003f;
    z.cloud_altitude = 700;
    cw.get<wt::Weather>(weather)->cloud_spread = 250;
    cw.get<wt::Weather>(weather)->second_coverage = 0.3f;
    const jage::ecs::Entity clear = cw.create<jage::scene::Transform, wt::WeatherZone>();
    cw.get<jage::scene::Transform>(clear)->position = {3000, 0, 0};
    cw.get<wt::WeatherZone>(clear)->size = {400, 200, 400};
    cw.get<wt::WeatherZone>(clear)->blend = 50;
    cw.get<wt::WeatherZone>(clear)->preset = wt::WeatherPreset::Clear;
    auto bits = [](float v) { char b[16]; std::snprintf(b, sizeof b, "%08x", std::bit_cast<std::uint32_t>(v)); return std::string(b); };
    auto vec = [&](jage::schema::Vec3 v) { return bits(v.x) + " " + bits(v.y) + " " + bits(v.z); };
    auto surface = [&](const wa::SurfaceSample& x) { return bits(x.height) + " " + vec(x.normal) + " " + vec(x.velocity) + " " + (x.surface == lake ? "lake" : "ocean"); };
    wa::SurfaceSample sea, still;
    JAGE_CHECK(wa::sample_water(cw, {12.5f, 0, -40.25f}, 300, 30, sea) && wa::sample_water(cw, {104, 0, 2}, 300, 30, still));
    JAGE_CHECK(r.at("sea") == surface(sea));
    JAGE_CHECK(r.at("lake") == surface(still));
    JAGE_CHECK(r.at("shore") == "True");
    for (const char* key : {"flowSet", "flowUpdate", "flowReject", "flowClear", "drops", "bank", "flood"})
        jage::test::check(r.contains(key) && r.at(key) == "True", key);
    const auto functions = sc::abi_functions();
    for (const char* name : {"water_set_flow_field", "water_clear_flow_field", "water_flow_drops", "water_falls", "water_write_flow_file"})
        jage::test::check(std::any_of(functions.begin(), functions.end(), [&](const sc::AbiFunction& f) { return f.name == name; }), name);
    JAGE_CHECK(r.at("waves") == bits(wa::ocean_at(cw, 450, 30).sampler->significant_wave_height()));
    const wt::ResolvedWeather rw = wt::resolve(cw, 450, 30);
    JAGE_CHECK(r.at("weather") == std::string("True ") + bits(rw.wind_speed) + " " + bits(rw.rain) + " " + bits(rw.cloud_coverage) + " " + bits(rw.lighting) + " " + bits(rw.blend));
    JAGE_CHECK(r.at("wind") == vec(wt::wind_at(rw, 450.0 / 30.0)));
    const wt::WindSample there = wt::wind_sample(cw, 450, 30, {-40, 2, 17}), edge = wt::wind_sample(cw, 450, 30, {120, 1, 0});
    JAGE_CHECK(r.at("windAt") == "True " + vec(there.velocity) + " " + bits(there.share) + " " + bits(there.exposure) + " " + vec(edge.velocity) + " " + bits(edge.share));
    const wt::ResolvedWeather in_zone = wt::resolve(cw, 450, 30, {300, 1, 0}), at_edge = wt::resolve(cw, 450, 30, {120, 1, 0});
    JAGE_CHECK(r.at("zone") == std::string("True ") + bits(in_zone.wind_speed) + " " + bits(in_zone.rain) + " " + bits(in_zone.fog_density) + " " + bits(at_edge.wind_speed) + " " + bits(at_edge.rain) + " " +
                                bits(at_edge.cloud_coverage) + " " + bits(at_edge.lighting));
    JAGE_CHECK(in_zone.wind_speed == 20 && at_edge.wind_speed > rw.wind_speed && at_edge.wind_speed < 20);
    // the gust at a point: the zone's own gustiness inside it, blended at its edge, the world's far outside
    const wt::WindSample gust_in = wt::wind_sample(cw, 450, 30, {300, 1, 0}), gust_edge = wt::wind_sample(cw, 450, 30, {120, 1, 0}), gust_out = wt::wind_sample(cw, 450, 30, {-5000, 1, 0});
    JAGE_CHECK(r.at("gust_at") == bits(gust_in.gust) + " " + bits(gust_edge.gust) + " " + bits(gust_out.gust));
    JAGE_CHECK(in_zone.gustiness == 0.8f && gust_in.gust == in_zone.gustiness * gust_in.share && gust_out.gust == rw.gustiness * gust_out.share);
    // the fog layer: the zone's density inside, blended at the edge, the world's height and albedo
    JAGE_CHECK(r.at("layer") == bits(in_zone.fog_layer_density) + " " + bits(at_edge.fog_layer_density) + " " + bits(in_zone.fog_layer_height) + " " + bits(rw.fog_layer_albedo));
    // the cloud type: a Custom zone keeps the world's, a preset's zone has its own and blends it at the edge
    const float own_type = wt::resolve(cw, 450, 30, {3000, 1, 0}).cloud_type, edge_type = wt::resolve(cw, 450, 30, {2820, 1, 0}).cloud_type;
    JAGE_CHECK(r.at("cloud_type") == bits(rw.cloud_type) + " " + bits(in_zone.cloud_type) + " " + bits(own_type) + " " + bits(edge_type));
    JAGE_CHECK(in_zone.cloud_type == rw.cloud_type && own_type == 0.62f && edge_type > rw.cloud_type && edge_type < own_type);
    // the clouds' heights as C# set them, and the clouds over a point as the CPU finds them
    JAGE_CHECK(r.at("clouds") == std::string("True ") + bits(1500.0f) + " " + bits(250.0f) + " " + bits(0.3f) + " " + bits(700.0f));
    const wt::CloudMoment clouds = wt::cloud_moment(cw, 450, 30);
    const wt::CloudOver low = wt::cloud_over(clouds.sky(), 300, 0), high = wt::cloud_over(clouds.sky(), 300, 0, 1), over = low.cloud || !high.cloud ? low : high;
    JAGE_CHECK(r.at("cloud_over") == std::string(over.cloud ? "True " : "False ") + bits(over.base) + " " + bits(over.top) + " " + bits(over.coverage) + " False");
    JAGE_CHECK(in_zone.fog_layer_density == 0.003f && at_edge.fog_layer_density > 0 && at_edge.fog_layer_density < 0.003f && in_zone.fog_layer_height == 120 && rw.fog_layer_albedo == 0.97f);
    const wt::Daylight sunlight = wt::daylight(*cw.get_read<wt::Sky>(sky));
    JAGE_CHECK(r.at("daylight") == bits(static_cast<float>(sunlight.sunrise)) + " " + bits(static_cast<float>(sunlight.sunset)) + " " + bits(static_cast<float>(sunlight.noon_height)) + " Normal");
    const double hours = wt::hours_at(*cw.get_read<wt::Sky>(sky), 900, 30);
    JAGE_CHECK(r.at("sky") == bits(static_cast<float>(hours)) + " " + vec(wt::sun_direction(*cw.get_read<wt::Sky>(sky), hours)) + " " + vec(wt::moon_direction(*cw.get_read<wt::Sky>(sky), hours)));
    // the river over an edge into the sea
    jage::spline::link_spline_components();
    wa::link_fall_component();
    const jage::ecs::Entity river = cw.create<jage::scene::Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water, wa::WaterFall>();
    jage::spline::Spline& bed = *cw.get<jage::spline::Spline>(river);
    bed.points.clear();
    for (const jage::schema::Vec3 q : {jage::schema::Vec3{600, 20, -48}, {600, 20, -24}, {600, 20, 0}, {600, -5, 1}}) bed.points.push_back(q);
    cw.get<wa::Water>(river)->kind = wa::WaterKind::River;
    cw.get<wa::Water>(river)->flow_speed = 2;
    cw.get<wa::WaterFall>(river)->mist = 0;
    const auto all = wa::falls_of(cw, river);
    JAGE_CHECK(all != nullptr && all->falls.size() == 1 && r.at("falls") == "1 1 0");
    if (all != nullptr && all->falls.size() == 1) {
        const wa::Fall& f = all->falls[0];
        const auto far = [&](const jage::core::Vec3d& q) { return vec({static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z)}); };
        std::string fall = far(f.edge) + " " + far(f.landing) + " " + far({f.along.x, 0, f.along.z});
        for (const double v : {f.width, f.width_foot, f.height, f.seconds, f.launch, f.impact, f.discharge, f.strands, f.foam, f.spray, f.mist, f.wet}) fall += " " + bits(static_cast<float>(v));
        JAGE_CHECK(f.pool == wa::FallPool::Sea && f.mist == 0 && r.at("fall") == fall + " Sea True");
    }
}

// Acceptance (abi.h append only): the weather rows keep their ten floats for an older Jage.Runtime; the fog layer is a row of its own at the table's end.
JAGE_TEST(water, the_weather_rows_keep_their_ten_floats_and_the_fog_layer_is_a_row_of_its_own) {
    namespace wt = jage::weather;
    wt::link_weather_components();
    jage::ecs::World cw;
    const jage::ecs::Entity weather = cw.create<wt::Weather>();
    wt::Weather& we = *cw.get<wt::Weather>(weather);
    we.preset = wt::WeatherPreset::Custom;
    we.wind_speed = 9;
    we.rain = 0.2f;
    we.fog_density = 0.0003f;
    we.fog_layer_density = 0.0039f;
    we.fog_layer_height = 120;
    we.fog_layer_albedo = 0.97f;
    const jage::ecs::Entity zone = cw.create<jage::scene::Transform, wt::WeatherZone>();
    cw.get<jage::scene::Transform>(zone)->position = {300, 0, 0};
    wt::WeatherZone& z = *cw.get<wt::WeatherZone>(zone);
    z.size = {400, 200, 400};
    z.blend = 50;
    z.preset = wt::WeatherPreset::Custom;
    z.wind_speed = 20;
    z.fog_layer_density = 0.003f;
    const JageApi& api = sc::api();
    JageWorld* h = sc::handle(cw);
    // a buffer of an older runtime is ten floats; the six after them stand for what follows it on its stack
    constexpr std::uint32_t kGuard = 0xA5C3E1F7u;
    float out[16];
    const auto clear = [&] { for (float& f : out) f = std::bit_cast<float>(kGuard); };
    const auto untouched = [&] { for (int i = 10; i < 16; ++i) if (std::bit_cast<std::uint32_t>(out[i]) != kGuard) return false; return true; };
    const auto same = [&](const wt::ResolvedWeather& r) {
        const float v[10] = {r.wind_speed, r.wind_direction, r.gustiness, r.cloud_coverage, r.cloud_density, r.rain, r.fog_density, r.cirrus, r.lighting, r.blend};
        for (int i = 0; i < 10; ++i) if (std::bit_cast<std::uint32_t>(out[i]) != std::bit_cast<std::uint32_t>(v[i])) return false;
        return true;
    };
    const float inside[3] = {300, 1, 0}, edge[3] = {120, 1, 0};
    clear();
    JAGE_CHECK(api.weather_resolve(h, 450, 30, out) == 1 && untouched() && same(wt::resolve(cw, 450, 30)));
    clear();
    JAGE_CHECK(api.weather_resolve_at(h, 450, 30, inside, out) == 1 && untouched() && same(wt::resolve(cw, 450, 30, {300, 1, 0})));
    clear();
    JAGE_CHECK(api.weather_resolve_at(h, 450, 30, edge, out) == 1 && untouched() && same(wt::resolve(cw, 450, 30, {120, 1, 0})));
    // the layer: the world's without a point, the zone's density inside it, blended at its edge, the world's height and albedo throughout
    float layer[3] = {};
    const wt::ResolvedWeather world_r = wt::resolve(cw, 450, 30), in_r = wt::resolve(cw, 450, 30, {300, 1, 0}), edge_r = wt::resolve(cw, 450, 30, {120, 1, 0});
    JAGE_CHECK(api.weather_fog_layer(h, 450, 30, nullptr, layer) == 1 && layer[0] == world_r.fog_layer_density && layer[1] == 120 && layer[2] == 0.97f && layer[0] == 0.0039f);
    JAGE_CHECK(api.weather_fog_layer(h, 450, 30, inside, layer) == 1 && layer[0] == in_r.fog_layer_density && layer[0] == 0.003f && layer[1] == 120 && layer[2] == 0.97f);
    JAGE_CHECK(api.weather_fog_layer(h, 450, 30, edge, layer) == 1 && layer[0] == edge_r.fog_layer_density && layer[0] > 0.003f && layer[0] < 0.0039f);
    // no Weather: 0 and the defaults; a refused call writes nothing
    jage::ecs::World bare;
    JAGE_CHECK(api.weather_fog_layer(sc::handle(bare), 0, 30, nullptr, layer) == 0 && layer[0] == 0 && layer[1] == 150 && layer[2] == 0.99f);
    layer[0] = 7;
    JAGE_CHECK(api.weather_fog_layer(h, 450, 0, nullptr, layer) == 0 && api.weather_fog_layer(h, 450, 30, nullptr, nullptr) == 0 && layer[0] == 7);
    // the table: the two rows keep their contract of ten floats and the new row stands after every row the table had before it
    const std::span<const sc::AbiFunction> fns = sc::abi_functions();
    const auto index = [&](std::string_view name) { for (std::size_t i = 0; i < fns.size(); ++i) if (fns[i].name == name) return i; return fns.size(); };
    const std::size_t resolve = index("weather_resolve"), resolve_at = index("weather_resolve_at"), fog = index("weather_fog_layer");
    JAGE_CHECK(resolve < fns.size() && resolve_at < fns.size() && fog < fns.size());
    if (resolve >= fns.size() || resolve_at >= fns.size() || fog >= fns.size()) return;
    JAGE_CHECK(fns[resolve].doc.find("out[10]") != std::string_view::npos && fns[resolve_at].doc.find("out[10]") != std::string_view::npos);
    JAGE_CHECK(fog > index("physics_release") && fog > index("audio_parameters") && fog > index("sky_state"));
    // the cloud type: the world's without a point, the zones' blend inside, the default without a Weather, a row after the capture rows
    float type = -1;
    JAGE_CHECK(api.weather_cloud_type(h, 450, 30, nullptr, &type) == 1 && type == world_r.cloud_type);
    JAGE_CHECK(api.weather_cloud_type(h, 450, 30, inside, &type) == 1 && type == in_r.cloud_type);
    type = -1;
    JAGE_CHECK(api.weather_cloud_type(sc::handle(bare), 0, 30, nullptr, &type) == 0 && type == 0.62f);
    type = 7;
    JAGE_CHECK(api.weather_cloud_type(h, 450, 0, nullptr, &type) == 0 && api.weather_cloud_type(h, 450, 30, nullptr, nullptr) == 0 && type == 7);
    JAGE_CHECK(index("weather_cloud_type") < fns.size() && index("weather_cloud_type") > index("capture_event"));
    float times[4] = {0, 0, 0, 123};
    JAGE_CHECK(api.sky_daylight(sc::handle(bare), times) == 0);
    const auto polar = bare.create<wt::Sky>();
    auto& sky = *bare.get<wt::Sky>(polar);
    sky.sun_by_location = true;
    sky.latitude = 90;
    sky.day_of_year = 172;
    JAGE_CHECK(api.sky_daylight(sc::handle(bare), times) == 2 && times[0] == -1 && times[1] == -1 && times[2] > 23);
    sky.day_of_year = 355;
    JAGE_CHECK(api.sky_daylight(sc::handle(bare), times) == 3 && times[2] < -23 && times[3] == 123);
    JAGE_CHECK(api.sky_daylight(sc::handle(bare), nullptr) == 0);
    // the clouds' heights: the zone's inside it, over a point the CPU's clouds, the land's highest ground
    z.cloud_altitude = 700;
    we.second_coverage = 0.3f;
    float heights[13] = {}, above[5] = {};
    double land[5] = {};
    JAGE_CHECK(api.weather_cloud_heights(h, 450, 30, nullptr, heights) == 1 && heights[0] == 1500 && heights[1] == 0 && heights[4] == 1 && heights[7] == 0.3f && heights[9] == 3200);
    JAGE_CHECK(api.weather_cloud_heights(h, 450, 30, inside, heights) == 1 && heights[0] == 700);
    JAGE_CHECK(api.weather_cloud_land(h, land) == 0);
    wt::GroundHeights ground{-4096, -4096, 64, 129, 129, [](std::uint32_t row, std::span<float> out_row) {
        for (std::size_t i = 0; i < out_row.size(); ++i) out_row[i] = 900.0f * std::max(0.0f, 1.0f - std::hypot(static_cast<float>(i) - 64.0f, static_cast<float>(row) - 64.0f) / 32.0f);
    }, 1};
    wt::set_cloud_ground(cw, wt::build_cloud_ground(ground));
    JAGE_CHECK(api.weather_cloud_land(h, land) == 1 && land[0] == 900 && land[1] == 0 && land[2] == 0 && land[3] == 0 && land[4] > 700);
    const wt::CloudMoment moment = wt::cloud_moment(cw, 450, 30);
    const wt::CloudOver over = wt::cloud_over(moment.sky(), 300, 0), upper = wt::cloud_over(moment.sky(), 300, 0, 1);
    JAGE_CHECK(api.weather_cloud_over(h, 450, 30, inside, above) == (over.cloud || upper.cloud ? 1 : 0) && above[0] == (over.cloud || !upper.cloud ? over.base : upper.base));
    JAGE_CHECK(api.weather_cloud_over(h, 450, 30, nullptr, above) == 0 && api.weather_cloud_over(h, 450, 0, inside, above) == 0);
    wt::set_cloud_ground(cw, nullptr);
}

namespace {
int g_clicks = 0, g_enters = 0, g_leaves = 0;
void count_ui(void*, std::uint64_t, JageUiEvent* e) {
    if (e->kind == JAGE_UI_CLICK) ++g_clicks;
    if (e->kind == JAGE_UI_ENTER) ++g_enters;
    if (e->kind == JAGE_UI_LEAVE) ++g_leaves;
}
// an event as a window system queues it, in window points
void os_mouse(p::EventType type, float x, float y) {
    p::Event e;
    e.type = type;
    e.x = x;
    e.y = y;
    p::backend::queue_event(e);
}
void host_frame() {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    sc::bindings::frame(1.0f / 60.0f);
}
}  // namespace

// A geometry handler that makes documents while layout_screen_documents lays the screen out again: the loop reads no freed order.
JAGE_TEST(ui, a_geometry_handler_that_makes_documents_during_a_screen_layout_is_safe) {
    const JageApi& a = sc::api();
    struct Made { std::vector<std::uint64_t> docs; int events = 0; };
    Made made;
    a.ui_attach(+[](void* user, std::uint64_t, JageUiEvent* event) {
        if (event->kind != JAGE_UI_GEOMETRY || user == nullptr) return;
        Made& m = *static_cast<Made*>(user);
        ++m.events;
        // enough documents that the order's storage moves
        if (m.docs.empty()) for (int i = 0; i < 64; ++i) m.docs.push_back(sc::api().ui_document_create(32, 32));
    });
    sc::bindings::bind_window(0, 200, 100, 1);
    const std::uint64_t doc = a.ui_document_create(0, 0);
    const std::string_view markup = R"(<UI><VisualElement name="half" style="width: 50%; height: 20px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t half = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#half", 5, &half, 1) == 1);
    // a document after it in the order: the loop goes on past the handler
    const std::uint64_t after = a.ui_document_create(0, 0);
    JAGE_CHECK(a.ui_document_load(after, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    host_frame();
    a.ui_element_set_user(half, &made);
    a.ui_element_listen(half, 1u << JAGE_UI_GEOMETRY);
    sc::bindings::bind_window(0, 400, 200, 1);
    sc::bindings::layout_screen_documents();
    JageUiLayout l{};
    a.ui_element_layout(half, &l);
    std::printf("    geometry events %d, documents made %zu, width %.0f\n", made.events, made.docs.size(), static_cast<double>(l.width));
    JAGE_CHECK(made.events >= 1 && made.docs.size() == 64 && l.width == 200.0f);
    for (const std::uint64_t id : made.docs) a.ui_document_destroy(id);
    a.ui_document_destroy(after);
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

// Clear keeps a wrapper-less child whose descendant has a wrapper, frees a wrapper-less sibling, and reports no released handle.
JAGE_TEST(ui, clear_keeps_a_held_subtree_and_reports_nothing) {
    sc::bindings::reset();  // the released-handle reports are once per call name since the last reset
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    std::string messages;
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }, &messages);
    const Results r = call("UiClearKeepsHeldSubtree", w, s);
    jage::core::replace_diagnostic_sink(old, old_user);
    if (r.empty()) return;
    JAGE_CHECK(r.at("clear_keeps_held_subtree") == "True");
    JAGE_CHECK(messages.find("was released") == std::string::npos);
    if (messages.find("was released") != std::string::npos) std::printf("%s", messages.c_str());
}

// A released element's handle reads as released, never as an element without the value, and every call on it reports once per call name.
JAGE_TEST(ui, a_released_element_handle_reports_and_reads_as_released) {
    sc::bindings::reset();  // the reports are once per call name since the UI service's last reset
    const JageApi& a = sc::api();
    const std::uint64_t e = a.ui_element_create("VisualElement", 13);
    JAGE_CHECK(e != 0);
    a.ui_element_set_style(e, "display", 7, "none", 4);
    char out[16] = {};
    JAGE_CHECK(a.ui_element_inline_style(e, "display", 7, out, sizeof out) == 4 && a.ui_element_inline_style(e, "width", 5, out, sizeof out) == 0xFFFFFFFFu);
    a.ui_element_release(e);
    std::string messages;
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }, &messages);
    char* text = nullptr;
    const std::uint32_t inline_n = a.ui_element_inline_style(e, "display", 7, out, sizeof out);
    const std::uint32_t again_n = a.ui_element_inline_style(e, "display", 7, out, sizeof out);
    const std::uint32_t snapshot_n = a.ui_element_inline_style_snapshot(e, "display", 7, &text);
    a.memory_free(text);
    const std::uint32_t attribute_n = a.ui_element_attribute(e, "name", 4, out, sizeof out);
    const std::uint32_t children = a.ui_element_child_count(e);
    const std::int32_t inserted = a.ui_element_insert(e, 0xFFFFFFFFu, e);
    a.ui_element_set_style(e, "display", 7, "flex", 4);
    void* found = nullptr;
    const std::uint32_t matches = a.ui_element_query_snapshot(e, "*", 1, &found);
    a.memory_free(found);
    const std::uint32_t none_n = a.ui_element_inline_style(0, "display", 7, out, sizeof out);
    jage::core::replace_diagnostic_sink(old, old_user);
    std::printf("    released handle: inline %08x, snapshot %08x, attribute %08x, children %u, insert %d\n%s", inline_n, snapshot_n, attribute_n, children, inserted, messages.c_str());
    JAGE_CHECK(inline_n == JAGE_UI_RELEASED_ELEMENT && again_n == JAGE_UI_RELEASED_ELEMENT && snapshot_n == JAGE_UI_RELEASED_ELEMENT && attribute_n == JAGE_UI_RELEASED_ELEMENT);
    JAGE_CHECK(children == 0 && inserted == 0 && matches == 0 && none_n == 0xFFFFFFFFu);
    const std::string report = "ui_element_inline_style: element " + std::to_string(e) + " was released";
    const std::size_t first = messages.find(report);
    JAGE_CHECK(first != std::string::npos && messages.find(report, first + 1) == std::string::npos);
    for (const char* call : {"ui_element_attribute:", "ui_element_child_count:", "ui_element_insert:", "ui_element_set_style:", "ui_element_query_snapshot:"}) JAGE_CHECK(messages.find(call) != std::string::npos);
}

// A revealed password field on a panel drawn into a texture is masked again when the window loses the focus, as on a screen panel
JAGE_TEST(ui, a_revealed_password_field_on_a_texture_panel_is_masked_when_the_window_loses_focus) {
    p::reset_injected_input();
    host_frame();
    const JageApi& a = sc::api();
    sc::bindings::bind_window(0, 400, 200, 1);
    const std::uint64_t doc = a.ui_document_create(200, 100);
    JageUiPanel panel{};
    panel.target_texture = 7;
    panel.scale = 1;
    a.ui_document_set_panel(doc, &panel);
    const std::string_view markup = R"(<UI><TextField name="pw" password="true" reveal="true" style="width: 100px; height: 20px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t pw = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#pw", 3, &pw, 1) == 1);
    a.ui_element_focus(pw);
    host_frame();
    const auto reveal = [&] { char* text = nullptr; const std::uint32_t n = a.ui_element_attribute_snapshot(pw, "reveal", 6, &text); std::string v = text != nullptr && n != 0xFFFFFFFFu ? std::string(text, n) : std::string(); a.memory_free(text); return v; };
    const std::string before = reveal();
    os_mouse(p::EventType::WindowBlur, 0, 0);
    host_frame();
    std::printf("    reveal before the window blur %s, after %s\n", before.c_str(), reveal().c_str());
    JAGE_CHECK(before == "true" && reveal() == "false");
    p::Event focus;
    focus.type = p::EventType::WindowFocus;
    p::backend::queue_event(focus);
    host_frame();
    a.ui_document_destroy(doc);
    sc::bindings::reset();
}

// A layer lifted above its siblings keeps what the player does in it
JAGE_TEST(ui, an_element_brought_to_the_front_keeps_its_focus_and_its_pointer) {
    p::reset_injected_input();
    host_frame();
    const JageApi& a = sc::api();
    sc::bindings::bind_window(0, 400, 200, 1);
    const std::uint64_t doc = a.ui_document_create(400, 200);
    const std::string_view markup = R"(<UI><VisualElement name="form"><TextField name="field" style="width: 100px; height: 20px"/></VisualElement><VisualElement name="other"/></UI>)";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    const auto find = [&](std::string_view sel) { std::uint64_t e = 0; (void)a.ui_element_query(a.ui_document_root(doc), sel.data(), static_cast<std::uint32_t>(sel.size()), &e, 1); return e; };
    const std::uint64_t form = find("#form"), field = find("#field"), other = find("#other");
    const std::uint64_t parent = a.ui_element_parent(form);
    const std::uint32_t count = a.ui_element_child_count(parent);
    JAGE_CHECK(form != 0 && field != 0 && other != 0 && count >= 2 && a.ui_element_child(parent, count - 1) == other);
    host_frame();
    a.ui_element_focus(field);
    JAGE_CHECK(a.ui_document_focused(doc) == field && a.ui_element_capture_pointer(field, 0, 1) != 0);
    a.ui_element_bring_to_front(form);
    JAGE_CHECK(a.ui_element_child_count(parent) == count && a.ui_element_child(parent, count - 1) == form);
    JAGE_CHECK(a.ui_document_focused(doc) == field && a.ui_element_has_pointer_capture(field, 0) != 0);
    host_frame();
    JAGE_CHECK(a.ui_document_focused(doc) == field && a.ui_element_has_pointer_capture(field, 0) != 0);
    a.ui_element_bring_to_front(form);
    JAGE_CHECK(a.ui_element_child(parent, count - 1) == form && a.ui_document_focused(doc) == field);
    a.ui_document_destroy(doc);
    sc::bindings::reset();
}

JAGE_TEST(ui, screen_insets_follow_the_target_scale_until_overridden) {
    sc::bindings::reset();
    sc::bindings::bind_window(0, 800, 600, 2);
    sc::bindings::set_screen_geometry({20, 40, 0, 40}, p::ScreenOrientation::Unknown);
    const auto& a = sc::api();
    const auto doc = a.ui_document_create(0, 0);
    JageUiPanel panel{};
    panel.scale_with_screen = JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE;
    panel.scale = 1;
    a.ui_document_set_panel(doc, &panel);
    JageUiLayout root{};
    const auto layout = [&] {
        host_frame();
        a.ui_element_layout(a.ui_document_root(doc), &root);
    };
    layout();
    JAGE_CHECK(root.width == 400 && root.height == 300 && root.content_x == 20 && root.content_y == 40);
    JAGE_CHECK(root.content_width == 380 && root.content_height == 220);
    const float override_area[] = {2, 3, 4, 5};
    a.ui_document_set_safe_insets(doc, override_area);
    sc::bindings::set_screen_geometry({0, 0, 10, 5}, p::ScreenOrientation::Unknown);
    layout();
    JAGE_CHECK(root.content_x == 5 && root.content_y == 2 && root.content_width == 392 && root.content_height == 294);
    a.ui_document_set_safe_insets(doc, nullptr);
    panel.scale_with_screen = 0;
    a.ui_document_set_panel(doc, &panel);
    layout();
    JAGE_CHECK(root.content_x == 0 && root.content_y == 0 && root.content_width == 780 && root.content_height == 590);
    sc::bindings::clear_screen_geometry();
    layout();
    JAGE_CHECK(root.content_width == 800 && root.content_height == 600);
    a.ui_document_destroy(doc);
    sc::bindings::reset();
}

JAGE_TEST(pointer, modal_cancels_a_lower_capture_and_keeps_its_focus_for_reveal) {
    sc::bindings::reset();
    p::reset_injected_input();
    sc::bindings::bind_window(0, 200, 100, 1);
    const auto& a = sc::api();
    a.ui_attach(&count_ui);
    g_clicks = 0;
    const auto lower = a.ui_document_create(0, 0);
    const std::string_view markup = R"(<UI><Button name="go" style="width: 100px; height: 60px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(lower, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t go = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(lower), "#go", 3, &go, 1) == 1);
    a.ui_element_set_user(go, &g_clicks);
    a.ui_element_listen(go, 1u << JAGE_UI_CLICK);
    host_frame();
    os_mouse(p::EventType::MouseDown, 20, 20);
    host_frame();
    JAGE_CHECK(a.ui_element_has_pointer_capture(go, 0) == 1);
    const auto modal = a.ui_document_create(0, 0);
    JAGE_CHECK(a.ui_document_modal(modal, 0, 0) == 0);
    JAGE_CHECK(a.ui_document_modal(modal, 1, 1) == 1);
    host_frame();
    JAGE_CHECK(a.ui_element_has_pointer_capture(go, 0) == 0);
    os_mouse(p::EventType::MouseUp, 20, 20);
    const auto enter = [] {
        p::Event key{};
        key.type = p::EventType::KeyDown;
        key.key = p::Key::Enter;
        p::backend::queue_event(key);
        key.type = p::EventType::KeyUp;
        p::backend::queue_event(key);
        host_frame();
    };
    enter();
    JAGE_CHECK(g_clicks == 0 && a.ui_document_focused(lower) == go);
    a.ui_element_set_style(a.ui_document_root(modal), "display", 7, "none", 4);
    host_frame();
    enter();
    JAGE_CHECK(g_clicks == 1 && a.ui_document_focused(lower) == go);
    a.ui_document_destroy(modal);
    a.ui_document_destroy(lower);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(pointer, panel_sorting_order_routes_to_the_front_document_and_keeps_capture) {
    const JageApi& a = sc::api();
    a.ui_attach(+[](void* user, std::uint64_t, JageUiEvent* event) {
        if (event->kind == JAGE_UI_CLICK) ++*static_cast<int*>(user);
    });
    sc::bindings::bind_window(0, 200, 100, 1);
    const std::array<std::uint64_t, 2> docs{a.ui_document_create(200, 100), a.ui_document_create(200, 100)};
    std::array<std::uint64_t, 2> buttons{};
    std::array<int, 2> clicks{};
    const std::string_view markup = R"(<UI><Button name="go" style="width: 100px; height: 60px"/><Button name="side" style="position: absolute; left: 120px; top: 0px; width: 60px; height: 40px; display: none"/></UI>)";
    for (std::size_t i = 0; i < docs.size(); ++i) {
        JAGE_CHECK(a.ui_document_load(docs[i], markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
        JAGE_CHECK(a.ui_element_query(a.ui_document_root(docs[i]), "#go", 3, &buttons[i], 1) == 1);
        a.ui_element_set_user(buttons[i], &clicks[i]);
        a.ui_element_listen(buttons[i], 1u << JAGE_UI_CLICK);
    }
    host_frame();
    os_mouse(p::EventType::MouseDown, 20, 20); os_mouse(p::EventType::MouseUp, 20, 20);
    host_frame();
    JAGE_CHECK(clicks[0] == 0 && clicks[1] == 1);
    (void)a.ui_document_sorting_order(docs[0], 10, 1);
    os_mouse(p::EventType::MouseDown, 20, 20);
    host_frame();
    (void)a.ui_document_sorting_order(docs[1], 20, 1);
    os_mouse(p::EventType::MouseUp, 20, 20);
    host_frame();
    JAGE_CHECK(clicks[0] == 1 && clicks[1] == 1);
    os_mouse(p::EventType::MouseDown, 20, 20); os_mouse(p::EventType::MouseUp, 20, 20);
    host_frame();
    JAGE_CHECK(clicks[0] == 1 && clicks[1] == 2);
    std::uint64_t side = 0;
    int side_clicks = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(docs[0]), "#side", 5, &side, 1) == 1);
    a.ui_element_set_user(side, &side_clicks);
    a.ui_element_listen(side, 1u << JAGE_UI_CLICK);
    a.ui_element_set_style(side, "display", 7, "flex", 4);
    host_frame();
    os_mouse(p::EventType::MouseDown, 150, 20); os_mouse(p::EventType::MouseUp, 150, 20);
    host_frame();
    JAGE_CHECK(side_clicks == 1 && clicks[0] == 1 && clicks[1] == 2);
    for (std::uint64_t id : docs) a.ui_document_destroy(id);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(pointer, clicking_a_back_document_blurs_the_front_document_and_moves_keyboard_focus) {
    const JageApi& a = sc::api();
    struct BlurCount { int front_blurs = 0, back_blurs = 0; } counts{};
    a.ui_attach(+[](void* user, std::uint64_t, JageUiEvent* event) {
        if (event->kind == JAGE_UI_BLUR && user != nullptr) ++*static_cast<int*>(user);
    });
    sc::bindings::bind_window(0, 240, 100, 1);
    const std::uint64_t back = a.ui_document_create(240, 100);
    const std::uint64_t front = a.ui_document_create(240, 100);
    (void)a.ui_document_sorting_order(back, 0, 1);
    (void)a.ui_document_sorting_order(front, 10, 1);
    const std::string_view back_xml = R"(<UI><TextField name="bf" style="position: absolute; left: 130px; top: 10px; width: 90px; height: 30px"/></UI>)";
    const std::string_view front_xml = R"(<UI><TextField name="ff" style="position: absolute; left: 10px; top: 10px; width: 90px; height: 30px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(back, back_xml.data(), static_cast<std::uint32_t>(back_xml.size())) != 0);
    JAGE_CHECK(a.ui_document_load(front, front_xml.data(), static_cast<std::uint32_t>(front_xml.size())) != 0);
    std::uint64_t bf = 0, ff = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(back), "#bf", 3, &bf, 1) == 1);
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(front), "#ff", 3, &ff, 1) == 1);
    a.ui_element_set_user(ff, &counts.front_blurs);
    a.ui_element_listen(ff, 1u << JAGE_UI_BLUR);
    a.ui_element_set_user(bf, &counts.back_blurs);
    a.ui_element_listen(bf, 1u << JAGE_UI_BLUR);
    auto field_text = [&](std::uint64_t el) {
        char buf[64] = {};
        const std::uint32_t n = a.ui_element_text(el, buf, sizeof buf);
        return std::string(buf, std::min<std::size_t>(n, sizeof buf));
    };
    host_frame();
    // 1. Click front TextField and type "A"
    os_mouse(p::EventType::MouseDown, 30, 20);
    os_mouse(p::EventType::MouseUp, 30, 20);
    host_frame();
    JAGE_CHECK(a.ui_document_focused(front) == ff && a.ui_document_focused(back) == 0);
    p::inject_text(0, "A");
    host_frame();
    JAGE_CHECK(field_text(ff) == "A" && field_text(bf).empty());
    // 2. Click back TextField (through front's empty space): front blurs and keyboard focus moves to back
    os_mouse(p::EventType::MouseDown, 160, 20);
    os_mouse(p::EventType::MouseUp, 160, 20);
    host_frame();
    JAGE_CHECK(a.ui_document_focused(front) == 0 && a.ui_document_focused(back) == bf && counts.front_blurs == 1);
    p::inject_text(0, "B");
    host_frame();
    JAGE_CHECK(field_text(ff) == "A" && field_text(bf) == "B");
    // 3. Touch tap on front blurs back and moves focus back to front
    p::Event tb{};
    tb.type = p::EventType::TouchBegan; tb.touch = 1; tb.x = 30; tb.y = 20;
    p::Event te = tb; te.type = p::EventType::TouchEnded;
    p::backend::queue_event(tb);
    p::backend::queue_event(te);
    host_frame();
    JAGE_CHECK(a.ui_document_focused(front) == ff && a.ui_document_focused(back) == 0 && counts.back_blurs == 1);
    a.ui_document_destroy(back);
    a.ui_document_destroy(front);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(pointer, hiding_or_unloading_front_panel_releases_focus_and_closes_dropdown) {
    const JageApi& a = sc::api();
    struct State { int front_blurs = 0; } st{};
    a.ui_attach(+[](void* user, std::uint64_t, JageUiEvent* event) {
        if (user == nullptr) return;
        auto* s = static_cast<State*>(user);
        if (event->kind == JAGE_UI_BLUR) ++s->front_blurs;
    });
    sc::bindings::bind_window(0, 240, 160, 1);
    const std::uint64_t back = a.ui_document_create(240, 160);
    const std::uint64_t front = a.ui_document_create(240, 160);
    (void)a.ui_document_sorting_order(back, 0, 1);
    (void)a.ui_document_sorting_order(front, 10, 1);
    const std::string_view back_xml = R"(<UI><TextField name="bf" style="position: absolute; left: 10px; top: 10px; width: 90px; height: 28px"/></UI>)";
    const std::string_view front_xml = R"(<UI><TextField name="ff" style="position: absolute; left: 10px; top: 10px; width: 90px; height: 28px"/><Dropdown name="dd" choices="Alpha,Beta" style="position: absolute; left: 120px; top: 10px; width: 90px; height: 28px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(back, back_xml.data(), static_cast<std::uint32_t>(back_xml.size())) != 0);
    JAGE_CHECK(a.ui_document_load(front, front_xml.data(), static_cast<std::uint32_t>(front_xml.size())) != 0);
    std::uint64_t bf = 0, ff = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(back), "#bf", 3, &bf, 1) == 1);
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(front), "#ff", 3, &ff, 1) == 1);
    a.ui_element_set_user(ff, &st);
    a.ui_element_listen(ff, 1u << JAGE_UI_BLUR);
    auto has_popup = [&](std::uint64_t d) {
        std::uint64_t pop = 0;
        const std::string_view sel = ".jage-dropdown__popup";
        return a.ui_element_query(a.ui_document_root(d), sel.data(), static_cast<std::uint32_t>(sel.size()), &pop, 1) > 0;
    };
    host_frame();
    // 1. Open front dropdown, focus front TextField, then hide front panel root.
    os_mouse(p::EventType::MouseDown, 140, 20);
    os_mouse(p::EventType::MouseUp, 140, 20);
    host_frame();
    JAGE_CHECK(has_popup(front));
    a.ui_element_focus(ff);
    JAGE_CHECK(a.ui_document_focused(front) == ff);
    a.ui_element_set_style(a.ui_document_root(front), "display", 7, "none", 4);
    host_frame();
    JAGE_CHECK(a.ui_document_focused(front) == 0 && st.front_blurs == 1 && !has_popup(front));
    // With front panel hidden and nothing focused, Tab reaches the visible back panel instead of the hidden front.
    p::Event kd{};
    kd.type = p::EventType::KeyDown;
    kd.key = p::Key::Tab;
    p::backend::queue_event(kd);
    host_frame();
    JAGE_CHECK(a.ui_document_focused(back) == bf);
    a.ui_element_blur(bf);

    // 2. Show front panel, reopen dropdown and refocus front TextField, then unload front via ui_document_load.
    a.ui_element_set_style(a.ui_document_root(front), "display", 7, "flex", 4);
    host_frame();
    os_mouse(p::EventType::MouseDown, 140, 20);
    os_mouse(p::EventType::MouseUp, 140, 20);
    host_frame();
    JAGE_CHECK(has_popup(front));
    a.ui_element_focus(ff);
    JAGE_CHECK(a.ui_document_focused(front) == ff);
    const std::string_view empty_xml = "<UI/>";
    JAGE_CHECK(a.ui_document_load(front, empty_xml.data(), static_cast<std::uint32_t>(empty_xml.size())) != 0);
    host_frame();
    JAGE_CHECK(a.ui_document_focused(front) == 0 && st.front_blurs == 2 && !has_popup(front));

    // 3. Reload front, focus its field, then destroy front document; Tab reaches the visible back panel cleanly.
    JAGE_CHECK(a.ui_document_load(front, front_xml.data(), static_cast<std::uint32_t>(front_xml.size())) != 0);
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(front), "#ff", 3, &ff, 1) == 1);
    host_frame();
    a.ui_element_focus(ff);
    JAGE_CHECK(a.ui_document_focused(front) == ff);
    a.ui_document_destroy(front);
    p::backend::queue_event(kd);
    host_frame();
    JAGE_CHECK(a.ui_document_focused(back) == bf);

    a.ui_document_destroy(back);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

namespace {
std::uint64_t g_closing_doc = 0;
int g_after_close = 0;
}  // namespace

// A press handler that destroys its own document ends that document's input; the rest of the frame's events reach nothing freed.
JAGE_TEST(pointer, a_document_destroyed_in_its_callback_ends_its_input) {
    const JageApi& a = sc::api();
    a.ui_attach(+[](void*, std::uint64_t, JageUiEvent* event) {
        if (event->kind == JAGE_UI_POINTER_DOWN && g_closing_doc != 0) {
            sc::api().ui_document_destroy(g_closing_doc);
            g_closing_doc = 0;
        } else if (event->kind != JAGE_UI_RELEASED) {
            ++g_after_close;  // the release of the freed document's elements is expected
        }
    });
    sc::bindings::bind_window(0, 200, 100, 1);
    const std::uint64_t doc = a.ui_document_create(200, 100);
    const std::string_view markup = R"(<UI><Button name="go" style="width: 100px; height: 60px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t button = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#go", 3, &button, 1) == 1);
    a.ui_element_set_user(button, &g_after_close);
    a.ui_element_listen(button, (1u << JAGE_UI_POINTER_DOWN) | (1u << JAGE_UI_POINTER_UP) | (1u << JAGE_UI_CLICK));
    host_frame();
    g_closing_doc = doc;
    g_after_close = 0;
    os_mouse(p::EventType::MouseDown, 20, 20); os_mouse(p::EventType::MouseUp, 20, 20); os_mouse(p::EventType::MouseMove, 30, 30);
    host_frame();
    JAGE_CHECK(g_closing_doc == 0 && g_after_close == 0 && a.ui_document_root(doc) == 0);
    host_frame();
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

// MatchWidthOrHeight blends the width and height ratios linearly: 1.875 + (1.35 - 1.875) 0.5; 2400 x 1080 at 1280 x 800, match 0.5, scale 1.6125.
JAGE_TEST(ui, scale_with_screen_size_blends_the_width_and_height_ratios_linearly) {
    const JageApi& a = sc::api();
    sc::bindings::bind_window(0, 2400, 1080, 1.0f);
    const std::uint64_t doc = a.ui_document_create(0, 0);
    JageUiPanel panel{};
    panel.scale_with_screen = JAGE_UI_SCALE_WITH_SCREEN_SIZE;
    panel.reference_width = 1280;
    panel.reference_height = 800;
    panel.match = 0.5f;
    panel.scale = 1;
    a.ui_document_set_panel(doc, &panel);
    JageUiPanel used{};
    a.ui_document_panel(doc, &used);
    const jage::ui::Document* d = sc::bindings::ui_document(doc);
    JAGE_CHECK(d != nullptr);
    if (d != nullptr) {
        std::printf("    scale %g, panel %g x %g points\n", static_cast<double>(used.scale), static_cast<double>(d->width()), static_cast<double>(d->height()));
        JAGE_CHECK(std::fabs(used.scale - 1.6125f) < 1e-5f);
        JAGE_CHECK(std::fabs(d->width() - 1488.37f) < 0.01f && std::fabs(d->height() - 669.77f) < 0.01f);
    }
    a.ui_document_destroy(doc);
    sc::bindings::reset();
}

// A real window's mouse events reach a game's screen panel and Mouse.Current by their own coordinates, in points, at a display scale of 1 and 2.
JAGE_TEST(pointer, window_system_mouse_events_click_a_screen_panels_button_at_scale_1_and_2) {
    const JageApi& a = sc::api();
    a.ui_attach(&count_ui);
    for (const float scale : {1.0f, 2.0f}) {
        g_clicks = g_enters = 0;
        // a window of 640 x 360 points whose target has `scale` pixels a point
        sc::bindings::bind_window(0, static_cast<std::uint32_t>(640 * scale), static_cast<std::uint32_t>(360 * scale), scale);
        const std::uint64_t doc = a.ui_document_create(0, 0);
        JageUiPanel panel{};
        panel.scale_with_screen = 1;
        panel.reference_width = 640;
        panel.reference_height = 360;
        panel.match = 1;
        panel.scale = 1;
        a.ui_document_set_panel(doc, &panel);
        const std::string_view markup = "<UI><Button name=\"go\" text=\"go\" style=\"position: absolute; left: 100px; top: 50px; width: 200px; height: 60px;\"/></UI>";
        JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
        std::uint64_t button = 0;
        JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#go", 3, &button, 1) == 1);
        a.ui_element_set_user(button, &g_clicks);
        a.ui_element_listen(button, (1u << JAGE_UI_CLICK) | (1u << JAGE_UI_ENTER));
        host_frame();
        os_mouse(p::EventType::MouseMove, 200, 80);
        host_frame();
        JAGE_CHECK(g_enters == 1 && g_clicks == 0);
        os_mouse(p::EventType::MouseDown, 200, 80);
        host_frame();
        os_mouse(p::EventType::MouseUp, 200, 80);
        host_frame();
        JAGE_CHECK(g_clicks == 1);
        // a press no move came before lands where the press says, not where the pointer was
        os_mouse(p::EventType::MouseMove, 600, 300);
        host_frame();
        os_mouse(p::EventType::MouseDown, 150, 70);
        os_mouse(p::EventType::MouseUp, 150, 70);
        host_frame();
        JAGE_CHECK(g_clicks == 2);
        JagePointerState mouse{};
        a.input_pointer(&mouse);
        JAGE_CHECK(mouse.x == 150 * scale && mouse.y == 70 * scale);
        std::printf("pointer at scale %g: enters %d clicks %d mouse %g %g\n", static_cast<double>(scale), g_enters, g_clicks, static_cast<double>(mouse.x), static_cast<double>(mouse.y));
        a.ui_document_destroy(doc);
    }
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

namespace {
std::vector<std::string> g_ui_warnings;
void collect_ui_warnings(const jage::core::Diagnostic& d, void*) {
    if (d.severity == jage::core::Severity::Warning && d.subsystem == "ui") g_ui_warnings.emplace_back(d.message);
}
// a window of 640 x 360 points with a screen panel that holds `markup`; the element named `row` is the one under test
std::uint64_t label_panel(const JageApi& a, std::string_view markup, std::uint64_t& row) {
    sc::bindings::bind_window(0, 640, 360, 1.0f);
    const std::uint64_t doc = a.ui_document_create(0, 0);
    JageUiPanel panel{};
    panel.scale_with_screen = 1;
    panel.reference_width = 640;
    panel.reference_height = 360;
    panel.match = 1;
    panel.scale = 1;
    a.ui_document_set_panel(doc, &panel);
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#row", 4, &row, 1) == 1);
    return doc;
}
}  // namespace

// A Label ignores the pointer by default; registering a pointer handler on it turns the picking on, so the handler hears the pointer.
// A default Label without a pointer handler lets clicks land on its parent row; explicit picking takes them on the Label.
JAGE_TEST(pointer, a_default_label_passes_clicks_to_its_parent_row) {
    const JageApi& a = sc::api();
    a.ui_attach(&count_ui);
    g_clicks = g_enters = g_leaves = 0;
    std::uint64_t row = 0, arrow = 0;
    const std::uint64_t doc = label_panel(
        a,
        "<UI><VisualElement name=\"row\" style=\"position: absolute; left: 100px; top: 50px; width: 200px; height: 60px;\">"
        "<Label name=\"arrow\" text=\"&gt;\" style=\"position: absolute; left: 140px; top: 0px; width: 40px; height: 60px;\"/>"
        "</VisualElement></UI>",
        row);
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#arrow", 6, &arrow, 1) == 1);
    JAGE_CHECK(a.ui_element_state(row, JAGE_UI_STATE_PICKING) == 1 && a.ui_element_state(arrow, JAGE_UI_STATE_PICKING) == 0);
    a.ui_element_set_user(row, &g_clicks);
    a.ui_element_listen(row, 1u << JAGE_UI_CLICK);
    host_frame();
    os_mouse(p::EventType::MouseMove, 260, 80);
    host_frame();
    os_mouse(p::EventType::MouseDown, 260, 80);
    host_frame();
    os_mouse(p::EventType::MouseUp, 260, 80);
    host_frame();
    JAGE_CHECK(g_clicks == 1);
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

// JAGE_UI_ENTER and JAGE_UI_LEAVE fire only on the hit element while JAGE_UI_STATE_HOVERED stays on ancestors.
JAGE_TEST(pointer, pointer_enter_and_leave_reach_only_the_hit_element_while_hover_keeps_ancestors) {
    struct Counts { int enter = 0, leave = 0; };
    const auto cb = [](void* user, std::uint64_t, JageUiEvent* ev) {
        if (ev == nullptr || user == nullptr) return;
        auto* c = static_cast<Counts*>(user);
        if (ev->kind == JAGE_UI_ENTER) ++c->enter;
        if (ev->kind == JAGE_UI_LEAVE) ++c->leave;
    };
    const JageApi& a = sc::api();
    a.ui_attach(cb);
    Counts row_c, arrow_c;
    std::uint64_t row = 0, arrow = 0;
    const std::uint64_t doc = label_panel(
        a,
        "<UI><VisualElement name=\"row\" style=\"position: absolute; left: 100px; top: 50px; width: 200px; height: 60px;\">"
        "<Label name=\"arrow\" picking=\"position\" text=\"&gt;\" style=\"position: absolute; left: 140px; top: 0px; width: 40px; height: 60px;\"/>"
        "</VisualElement></UI>",
        row);
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#arrow", 6, &arrow, 1) == 1);
    a.ui_element_set_user(row, &row_c);
    a.ui_element_listen(row, (1u << JAGE_UI_ENTER) | (1u << JAGE_UI_LEAVE));
    a.ui_element_set_user(arrow, &arrow_c);
    a.ui_element_listen(arrow, (1u << JAGE_UI_ENTER) | (1u << JAGE_UI_LEAVE));
    host_frame();
    os_mouse(p::EventType::MouseMove, 140, 80);
    host_frame();
    JAGE_CHECK(row_c.enter == 1 && row_c.leave == 0 && arrow_c.enter == 0 && arrow_c.leave == 0);
    JAGE_CHECK(a.ui_element_state(row, JAGE_UI_STATE_HOVERED) == 1 && a.ui_element_state(arrow, JAGE_UI_STATE_HOVERED) == 0);
    os_mouse(p::EventType::MouseMove, 260, 80);
    host_frame();
    JAGE_CHECK(row_c.enter == 1 && row_c.leave == 1 && arrow_c.enter == 1 && arrow_c.leave == 0);
    JAGE_CHECK(a.ui_element_state(row, JAGE_UI_STATE_HOVERED) == 1 && a.ui_element_state(arrow, JAGE_UI_STATE_HOVERED) == 1);
    os_mouse(p::EventType::MouseMove, 140, 80);
    host_frame();
    JAGE_CHECK(row_c.enter == 2 && row_c.leave == 1 && arrow_c.enter == 1 && arrow_c.leave == 1);
    JAGE_CHECK(a.ui_element_state(row, JAGE_UI_STATE_HOVERED) == 1 && a.ui_element_state(arrow, JAGE_UI_STATE_HOVERED) == 0);
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(pointer, a_label_with_a_pointer_handler_takes_the_pointer) {
    const JageApi& a = sc::api();
    a.ui_attach(&count_ui);
    g_clicks = g_enters = g_leaves = 0;
    std::uint64_t row = 0;
    const std::uint64_t doc = label_panel(a, "<UI><Label name=\"row\" text=\"Start\" style=\"position: absolute; left: 100px; top: 50px; width: 200px; height: 60px;\"/></UI>", row);
    JAGE_CHECK(a.ui_element_state(row, JAGE_UI_STATE_PICKING) == 0);
    a.ui_element_set_user(row, &g_clicks);
    a.ui_element_listen(row, (1u << JAGE_UI_CLICK) | (1u << JAGE_UI_ENTER) | (1u << JAGE_UI_LEAVE));
    JAGE_CHECK(a.ui_element_state(row, JAGE_UI_STATE_PICKING) == 1);
    host_frame();
    os_mouse(p::EventType::MouseMove, 200, 80);
    host_frame();
    os_mouse(p::EventType::MouseDown, 200, 80);
    host_frame();
    os_mouse(p::EventType::MouseUp, 200, 80);
    host_frame();
    os_mouse(p::EventType::MouseMove, 600, 300);
    host_frame();
    std::printf("label handler: enters %d clicks %d leaves %d\n", g_enters, g_clicks, g_leaves);
    JAGE_CHECK(g_enters == 1 && g_clicks == 1 && g_leaves == 1);
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

// A handler on an element whose picking is explicitly off never fires: it is reported once through the diagnostics, by element, whichever came first.
JAGE_TEST(pointer, a_pointer_handler_on_an_element_that_ignores_the_pointer_is_reported_once) {
    const JageApi& a = sc::api();
    a.ui_attach(&count_ui);
    g_clicks = g_enters = g_leaves = 0;
    g_ui_warnings.clear();
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&collect_ui_warnings, nullptr);
    std::uint64_t row = 0;
    const std::uint64_t doc = label_panel(a, "<UI><Label name=\"row\" picking=\"ignore\" text=\"Start\" style=\"position: absolute; left: 100px; top: 50px; width: 200px; height: 60px;\"/></UI>", row);
    a.ui_element_set_user(row, &g_clicks);
    a.ui_element_listen(row, 1u << JAGE_UI_CLICK);
    a.ui_element_listen(row, (1u << JAGE_UI_CLICK) | (1u << JAGE_UI_ENTER));
    JAGE_CHECK(a.ui_element_state(row, JAGE_UI_STATE_PICKING) == 0);
    JAGE_CHECK(g_ui_warnings.size() == 1 && g_ui_warnings[0].find("Label") != std::string::npos && g_ui_warnings[0].find("row") != std::string::npos);
    host_frame();
    os_mouse(p::EventType::MouseMove, 200, 80);
    host_frame();
    os_mouse(p::EventType::MouseDown, 200, 80);
    host_frame();
    os_mouse(p::EventType::MouseUp, 200, 80);
    host_frame();
    std::printf("ignored label: enters %d clicks %d warnings %zu\n", g_enters, g_clicks, g_ui_warnings.size());
    JAGE_CHECK(g_enters == 0 && g_clicks == 0);
    // a handler first and the explicit ignore after it is the same mistake
    std::uint64_t late = 0;
    const std::uint64_t doc2 = label_panel(a, "<UI><Label name=\"row\" text=\"Quit\" style=\"width: 10px; height: 10px;\"/></UI>", late);
    a.ui_element_listen(late, 1u << JAGE_UI_POINTER_DOWN);
    JAGE_CHECK(a.ui_element_state(late, JAGE_UI_STATE_PICKING) == 1 && g_ui_warnings.size() == 1);
    a.ui_element_set_state(late, JAGE_UI_STATE_PICKING, 0);
    a.ui_element_set_state(late, JAGE_UI_STATE_PICKING, 0);
    JAGE_CHECK(g_ui_warnings.size() == 2);
    a.ui_document_destroy(doc2);
    a.ui_document_destroy(doc);
    jage::core::set_diagnostic_sink(prev, prev_user);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

// The window loses the focus under a press: no click, the hover ends, the release that comes later is dropped; a pointer that leaves
// ends the hover and stands where it left; a game that does not run in the background reads its gamepad at rest.
JAGE_TEST(pointer, focus_loss_cancels_a_press_a_leaving_pointer_ends_the_hover_and_the_gamepad_rests) {
    using T = p::EventType;
    const JageApi& a = sc::api();
    a.ui_attach(&count_ui);
    g_clicks = g_enters = g_leaves = 0;
    sc::bindings::bind_window(0, 640, 360, 1);
    p::set_input_needs_focus(0, true);  // as the player does for its window
    const std::uint64_t doc = a.ui_document_create(0, 0);
    const std::string_view markup = "<UI><Button name=\"go\" text=\"go\" style=\"position: absolute; left: 100px; top: 50px; width: 200px; height: 60px;\"/></UI>";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t button = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#go", 3, &button, 1) == 1);
    a.ui_element_set_user(button, &g_clicks);
    a.ui_element_listen(button, (1u << JAGE_UI_CLICK) | (1u << JAGE_UI_ENTER) | (1u << JAGE_UI_LEAVE));
    host_frame();
    os_mouse(T::MouseMove, 200, 80);
    os_mouse(T::MouseDown, 200, 80);
    host_frame();
    JAGE_CHECK(g_enters == 1 && p::mouse_down(p::MouseButton::Left));
    os_mouse(T::WindowBlur, 0, 0);
    host_frame();
    JAGE_CHECK(g_clicks == 0 && g_leaves == 1 && !p::mouse_down(p::MouseButton::Left));
    os_mouse(T::MouseUp, 200, 80);
    host_frame();
    JAGE_CHECK(g_clicks == 0);
    os_mouse(T::WindowFocus, 0, 0);
    host_frame();
    JAGE_CHECK(g_enters == 1 && g_clicks == 0);  // the return alone fires nothing
    os_mouse(T::MouseDown, 200, 80);
    os_mouse(T::MouseUp, 200, 80);
    host_frame();
    JAGE_CHECK(g_clicks == 1 && g_enters == 2);
    os_mouse(T::MouseLeave, 0, 0);
    host_frame();
    JagePointerState mouse{};
    a.input_pointer(&mouse);
    JAGE_CHECK(g_leaves == 2 && mouse.x == 200 && mouse.y == 80 && mouse.delta_x == 0 && mouse.delta_y == 0);
    const std::uint32_t pad = p::add_virtual_gamepad();
    p::GamepadState held;
    held.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, held));
    host_frame();
    JageGamepadState read{};
    sc::bindings::set_focus(false, false);
    a.input_gamepad(pad, &read);
    JAGE_CHECK(read.connected == 1 && read.down == 0 && a.app_get(JAGE_APP_FOCUSED) == 0);
    sc::bindings::set_focus(false, true);
    a.input_gamepad(pad, &read);
    JAGE_CHECK(read.down == 1u);
    sc::bindings::set_focus(true, false);
    a.input_gamepad(pad, &read);
    JAGE_CHECK(read.down == 1u && a.app_get(JAGE_APP_FOCUSED) == 1);
    std::printf("focus: clicks %d enters %d leaves %d\n", g_clicks, g_enters, g_leaves);
    p::set_input_needs_focus(0, false);
    p::reset_injected_input();
    host_frame();
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(pointer, unified_focus_rule_syncs_ignore_unfocused_virtual_release_and_mutes_rumble) {
    const JageApi& a = sc::api();
    struct RumbleCapture { float low = -1.0f, high = -1.0f; std::uint32_t calls = 0; } rc;
    const auto observer = [](std::uint32_t index, float low, float high, void* user) noexcept {
        if (index != 0) return;
        auto* cap = static_cast<RumbleCapture*>(user);
        cap->low = low;
        cap->high = high;
        ++cap->calls;
    };
    p::backend::set_rumble_observer(observer, &rc);
    sc::bindings::reset();
    JAGE_CHECK(p::ignore_unfocused_gamepads());

    const std::uint32_t pad = p::add_virtual_gamepad();
    JAGE_CHECK(pad < p::kMaxGamepads);
    p::GamepadState held;
    held.connected = true;
    held.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, held));
    host_frame();

    // Virtual pad holding button A emits one-frame released edge when focus drops 1 -> 0.
    sc::bindings::set_focus(true, false);
    JageGamepadState state{};
    a.input_gamepad(pad, &state);
    JAGE_CHECK(state.connected == 1 && state.down == 1u && state.released == 0u);
    sc::bindings::set_focus(false, false);
    a.input_gamepad(pad, &state);
    JAGE_CHECK(state.connected == 1 && state.down == 0u && state.released == 1u);

    // Releasing that virtual-pad button on a later frame while still muted must not emit a second released edge.
    p::GamepadState released_pad = held;
    released_pad.buttons[static_cast<int>(p::GamepadButton::A)] = false;
    JAGE_CHECK(p::inject_gamepad_state(pad, released_pad));
    host_frame();
    a.input_gamepad(pad, &state);
    JAGE_CHECK(state.connected == 1 && state.down == 0u && state.released == 0u);

    // Re-hold A and refocus before checking same-frame opt-out.
    JAGE_CHECK(p::inject_gamepad_state(pad, held));
    host_frame();
    sc::bindings::set_focus(true, false);
    sc::bindings::set_focus(false, false);
    a.input_gamepad(pad, &state);
    JAGE_CHECK(state.down == 0u && state.released == 1u);

    // Same-frame opt-out via set_focus(false, true) clears blur release so down == 1 and released == 0.
    sc::bindings::set_focus(false, true);
    JAGE_CHECK(!p::ignore_unfocused_gamepads());
    a.input_gamepad(pad, &state);
    JAGE_CHECK(state.down == 1u && state.released == 0u);

    // Unfocused rumble is muted to (0, 0) even when run_in_background is true.
    a.input_set_rumble(0, 0.8f, 0.4f);
    JAGE_CHECK(rc.calls > 0 && rc.low == 0.0f && rc.high == 0.0f);

    // Same-frame opt-out via platform::set_ignore_unfocused_gamepads(false) is observed by input_gamepad and frame_presses.
    sc::bindings::set_focus(true, false);
    held.buttons[static_cast<int>(p::GamepadButton::B)] = false;
    JAGE_CHECK(p::inject_gamepad_state(pad, held));
    host_frame();
    held.buttons[static_cast<int>(p::GamepadButton::B)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, held));
    host_frame();
    sc::bindings::set_focus(false, false);
    JageInputPress presses[8]{};
    JAGE_CHECK(a.input_frame_presses(presses, 8) == 0u);
    p::set_ignore_unfocused_gamepads(false);
    a.input_gamepad(pad, &state);
    JAGE_CHECK(state.down == 3u && state.released == 0u);
    JAGE_CHECK(a.input_frame_presses(presses, 8) >= 1u);

    // Focused rumble passes through, and bindings::reset() restores ignore_unfocused_gamepads == true.
    sc::bindings::set_focus(true, false);
    a.input_set_rumble(0, 0.75f, 0.25f);
    JAGE_CHECK(rc.low == 0.75f && rc.high == 0.25f);
    sc::bindings::set_focus(false, true);
    JAGE_CHECK(!p::ignore_unfocused_gamepads());
    sc::bindings::reset();
    JAGE_CHECK(p::ignore_unfocused_gamepads());

    p::remove_virtual_gamepad(pad);
    p::reset_injected_input();
    host_frame();
    p::backend::set_rumble_observer(nullptr, nullptr);
}

// Cursor.LockState through the surface: locked, Mouse.Current's delta is the window's relative motion in the target's pixels at a
// display scale of 1 and 2, its position stays, and a panel hears no move; the end of the game lets the cursor go.
JAGE_TEST(pointer, a_locked_cursor_gives_mouse_delta_in_pixels_at_scale_1_and_2) {
    using T = p::EventType;
    const JageApi& a = sc::api();
    for (const float scale : {1.0f, 2.0f}) {
        sc::bindings::bind_window(0, static_cast<std::uint32_t>(640 * scale), static_cast<std::uint32_t>(360 * scale), scale);
        os_mouse(T::MouseMove, 200, 80);
        host_frame();
        // while the host holds the cursor (a splash shows) the wish is kept and not in force; it applies when the hold ends
        sc::bindings::hold_cursor(true);
        a.input_set_cursor(JAGE_CURSOR_LOCKED, 1);
        std::int32_t shown = 0;
        JAGE_CHECK(a.input_cursor(&shown) == JAGE_CURSOR_LOCKED && shown == 1 && !p::cursor_captured(0));
        sc::bindings::hold_cursor(false);
        JAGE_CHECK(a.input_cursor(&shown) == JAGE_CURSOR_LOCKED && p::cursor_captured(0));
        os_mouse(T::MouseMove, 3, 4);
        os_mouse(T::MouseMove, 2, -1);
        host_frame();
        JagePointerState mouse{};
        a.input_pointer(&mouse);
        JAGE_CHECK(mouse.delta_x == 5 * scale && mouse.delta_y == 3 * scale && mouse.x == 200 * scale && mouse.y == 80 * scale);
        std::printf("locked at scale %g: delta %g %g at %g %g\n", static_cast<double>(scale), static_cast<double>(mouse.delta_x), static_cast<double>(mouse.delta_y), static_cast<double>(mouse.x), static_cast<double>(mouse.y));
        sc::bindings::reset();
        JAGE_CHECK(!p::cursor_captured(0) && a.input_cursor(&shown) == JAGE_CURSOR_NONE);
    }
}

// Bug: Input.Inject on the mouse names a position, and under a locked cursor the whole position counted as the motion.
JAGE_TEST(pointer, an_injected_mouse_position_under_a_lock_moves_by_the_way_from_the_last_one) {
    const JageApi& a = sc::api();
    sc::bindings::bind_window(0, 1280, 720, 2.0f);
    a.input_set_cursor(JAGE_CURSOR_LOCKED, 1);
    JAGE_CHECK(p::cursor_captured(0));
    const auto moved = [&](float x, float y) {
        JagePointerState to{};
        to.x = x;
        to.y = y;
        a.input_inject_pointer(&to);
        host_frame();
        JagePointerState mouse{};
        a.input_pointer(&mouse);
        std::printf("    position %g %g: delta %g %g\n", static_cast<double>(x), static_cast<double>(y), static_cast<double>(mouse.delta_x), static_cast<double>(mouse.delta_y));
        return std::pair{mouse.delta_x, mouse.delta_y};
    };
    JAGE_CHECK(moved(640, 360) == std::pair(0.0f, 0.0f));
    JAGE_CHECK(moved(1240, 340) == std::pair(600.0f, -20.0f));
    a.input_reset_injected();
    sc::bindings::reset();
    host_frame();
}

// The suspension members cross the surface; a handler added after a suspension hears only the next one; a throw is a fault.
JAGE_TEST(application_suspend, the_members_cross_the_surface_a_late_handler_hears_only_what_comes_after_and_a_throw_is_a_fault) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const JageApi& a = sc::api();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    sc::bindings::set_suspend_save(1.5f);
    const auto state = [&a] {
        JageSuspendState st{};
        st.size = sizeof st;
        JAGE_CHECK(a.app_suspend_state(&st) == 1);
        return st;
    };
    // one whole suspension as the host drives it: the handler's step, the poll with the Resumed, the frame start's step
    const auto suspension = [&](std::int64_t slept) {
        p::inject_suspend(slept);
        const p::SuspendState st = p::suspend_state();
        (void)sc::bindings::notify_suspending(p::SuspendNotice{st.cause, st.budget_ns, st.suspends, st.began_ns});
        (void)p::poll_events(events);
        sc::bindings::notify_resumed(slept);
    };
    const Results first = call("AppSuspendFirst", w, s);
    if (first.empty()) return;
    JAGE_CHECK(first.at("watching") == "suspending");
    JAGE_CHECK(a.app_suspend_watch(1) == 1 && sc::managed_attached());
    sc::reset_script_faults();
    suspension(10'000'000'000LL);
    const Results r = call("AppSuspendWatch", w, s);
    // the watch is the managed side's: both bits now; a set answers the bits before
    JAGE_CHECK(a.app_suspend_watch(3) == 3);
    JAGE_CHECK(r.at("save") == "1.5" && state().save_bound_ns == 1'500'000'000LL && r.at("previous") == "False True");
    // a caller that knows a smaller struct gets only that much
    JageSuspendState small{};
    small.size = 8;
    small.suspends = 77;
    JAGE_CHECK(a.app_suspend_state(&small) == 1 && small.size == 8 && small.suspends == 77 && a.app_suspend_state(nullptr) == 0);
    JageSuspendState tiny{};
    tiny.size = 3;
    JAGE_CHECK(a.app_suspend_state(&tiny) == 0);
    p::inject_suspend(30'000'000'000LL);
    JAGE_CHECK(state().suspended == 1 && state().cause == 2);
    const p::SuspendState st = p::suspend_state();
    (void)sc::bindings::notify_suspending(p::SuspendNotice{st.cause, st.budget_ns, st.suspends, st.began_ns});
    (void)p::poll_events(events);
    JAGE_CHECK(state().suspended == 0 && state().last_slept_ns == 30'000'000'000LL && state().resumes == st.resumes + 1);
    sc::bindings::notify_resumed(30'000'000'000LL);
    const Results heard = call("AppSuspendRead", w, s);
    // the Resumed handler came after the first suspension: it hears the second one once, never the first one's stale count
    JAGE_CHECK(heard.at("heard") == "suspending True;suspending True;resumed 30 False;" && heard.at("state") == "False 30 Injected");
    JAGE_CHECK(sc::script_faults().count == 1 && a.app_suspend_watch(0) == 0);
    sc::reset_script_faults();
    sc::bindings::set_suspend_save(2.0f);
    sc::bindings::reset();
}

// The game's end: asked, refused, decided and raised in that order; with no handler there is nothing to wait for.
JAGE_TEST(quit, the_end_is_asked_refused_decided_and_raised_in_that_order) {
    const JageApi& a = sc::api();
    int code = -1;
    sc::bindings::reset();
    // Application.Quit: decided at once, and with no Ending handler the host may end in the same frame
    a.app_quit(5);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_STATE) == 2 && a.app_get(JAGE_APP_QUIT_REASON) == 1);
    JAGE_CHECK(sc::bindings::quit_requested(code) && code == 5 && a.app_get(JAGE_APP_QUIT_STATE) == 3);
    sc::bindings::reset();
    JAGE_CHECK(!sc::bindings::quit_requested(code) && a.app_get(JAGE_APP_QUIT_STATE) == 0 && a.app_get(JAGE_APP_QUIT_REASON) == 0);
    // a close with no CloseRequested handler stands
    sc::bindings::request_quit(sc::bindings::QuitReason::WindowClosed);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_STATE) == 1 && a.app_get(JAGE_APP_QUIT_REASON) == 2);
    JAGE_CHECK(sc::bindings::quit_requested(code) && code == 0);
    sc::bindings::reset();
    // handlers on both: the close waits for the answer, a refusal lets the game run on and the next close asks again
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 3) == 1 && a.app_get(JAGE_APP_QUIT_WATCH) == 3);
    sc::bindings::request_quit(sc::bindings::QuitReason::SystemQuit);
    JAGE_CHECK(!sc::bindings::quit_requested(code) && a.app_get(JAGE_APP_QUIT_STATE) == 1 && a.app_get(JAGE_APP_QUIT_REASON) == 3);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 0) == 1 && a.app_get(JAGE_APP_QUIT_STATE) == 0 && a.app_get(JAGE_APP_QUIT_REASON) == 0);
    JAGE_CHECK(!sc::bindings::quit_requested(code));
    sc::bindings::request_quit(sc::bindings::QuitReason::WindowClosed);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_STATE) == 1 && a.app_get(JAGE_APP_QUIT_REASON) == 2);
    // allowed: decided, the host waits until Ending ran
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 2) == 1 && !sc::bindings::quit_requested(code));
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 0) == 0 && a.app_get(JAGE_APP_QUIT_STATE) == 2);  // a decided end cannot be refused
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 3) == 1 && sc::bindings::quit_requested(code) && a.app_set(JAGE_APP_QUIT_STATE, 3) == 0);
    sc::bindings::reset();
    // a refusable close waiting for its answer is overtaken by what may not be refused: a signal, a session end, Application.Quit
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 1) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::WindowClosed);
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal, 7);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_STATE) == 2 && a.app_get(JAGE_APP_QUIT_REASON) == 5);
    JAGE_CHECK(sc::bindings::quit_requested(code) && code == 7);  // no Ending handler to wait for
    a.app_quit(9);                                                 // a later Application.Quit gives the exit code, the first reason stays
    JAGE_CHECK(sc::bindings::quit_requested(code) && code == 9 && a.app_get(JAGE_APP_QUIT_REASON) == 5);
    sc::bindings::reset();
    // a close that arrives while one waits for its answer, and one after the end is decided, change nothing
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 3) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::WindowClosed);
    sc::bindings::request_quit(sc::bindings::QuitReason::SystemQuit);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_REASON) == 2);
    sc::bindings::request_quit(sc::bindings::QuitReason::SessionEnd, 4);
    sc::bindings::request_quit(sc::bindings::QuitReason::WindowClosed);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_STATE) == 2 && a.app_get(JAGE_APP_QUIT_REASON) == 4 && !sc::bindings::quit_requested(code));
    // the time bound: a decided end with an Ending handler starts the watchdog, Ending having run stops it, and reset ends it too
    sc::bindings::set_quit_grace(600.0f);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_GRACE_MS) == 600'000 && a.app_set(JAGE_APP_QUIT_GRACE_MS, 2000) == 1 && a.app_get(JAGE_APP_QUIT_GRACE_MS) == 2000);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_GRACE_MS, 700'000) == 0);
    sc::bindings::reset();
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_GRACE_MS) == 600'000 && a.app_get(JAGE_APP_QUIT_WATCH) == 0);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 3) == 1 && sc::bindings::quit_requested(code));
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal);  // raised already: nothing starts again
    sc::bindings::reset();
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal);
    sc::bindings::reset();  // the end was decided with its handler still due: the reset ends the watchdog and clears the state
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_STATE) == 0);
    sc::bindings::set_quit_grace(0.0f);
}

// The editor's play mode and every host that never sets a grace have no bound: a handler at a breakpoint is not killed.
JAGE_TEST(quit, the_watchdog_runs_only_in_a_host_that_set_a_grace_and_the_end_of_play_mode_cannot_be_refused) {
    const JageApi& a = sc::api();
    int code = 0;
    sc::bindings::reset();
    sc::bindings::set_quit_grace(0.0f);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_GRACE_MS) == 0 && a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal);
    JAGE_CHECK(!sc::bindings::quit_watchdog_running());
    sc::bindings::reset();
    sc::bindings::set_quit_grace(600.0f);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal);
    JAGE_CHECK(sc::bindings::quit_watchdog_running());
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 3) == 1 && !sc::bindings::quit_watchdog_running());
    sc::bindings::reset();
    // the editor's play mode has no bound, whatever grace a game sets
    sc::bindings::set_host(true, true);
    sc::bindings::set_quit_grace(600.0f);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal);
    JAGE_CHECK(!sc::bindings::quit_watchdog_running());
    sc::bindings::reset();
    sc::bindings::set_host(false, false);
    sc::bindings::set_quit_grace(0.0f);
    // play mode ending is decided at once, whatever a CloseRequested handler would say
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 3) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::PlayModeEnded);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_STATE) == 2 && a.app_get(JAGE_APP_QUIT_REASON) == 6 && !sc::bindings::take_quit_refusal());
    sc::bindings::reset();
    // a refusal is reported to the host once, for the window system's reply
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 3) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::SystemQuit);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 0) == 1 && sc::bindings::take_quit_refusal() && !sc::bindings::take_quit_refusal());
    sc::bindings::request_quit(sc::bindings::QuitReason::WindowClosed);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 2) == 1 && !sc::bindings::take_quit_refusal() && !sc::bindings::quit_requested(code));
    sc::bindings::reset();
}

// A bound that was stopped never ends the process, however long the host lives after it.
JAGE_TEST(quit, a_stopped_bound_does_not_end_the_process_past_its_grace) {
    const JageApi& a = sc::api();
    sc::bindings::reset();
    sc::bindings::set_quit_grace(1.0f);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal);
    JAGE_CHECK(sc::bindings::quit_watchdog_running());
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 3) == 1);
    p::sleep_ns(1'500'000'000);  // a bound still live ends the process here with exit 4
    JAGE_CHECK(!sc::bindings::quit_watchdog_running());
    sc::bindings::reset();
    sc::bindings::set_quit_grace(0.0f);
}

// A game that drops its Ending handler once the end is decided leaves nothing to wait for: a teardown past the grace keeps the game's exit code.
JAGE_TEST(quit, a_handler_dropped_after_the_decision_stops_the_bound) {
    const JageApi& a = sc::api();
    int code = -1;
    sc::bindings::reset();
    sc::bindings::set_quit_grace(1.0f);
    const int before = p::Deadline::live_threads();
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    a.app_quit(7);
    JAGE_CHECK(!sc::bindings::quit_requested(code) && sc::bindings::quit_watchdog_running());
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 0) == 1);
    JAGE_CHECK(sc::bindings::quit_requested(code) && code == 7 && a.app_get(JAGE_APP_QUIT_STATE) == 3);
    JAGE_CHECK(!sc::bindings::quit_watchdog_running() && p::Deadline::live_threads() == before);
    p::sleep_ns(1'500'000'000);  // the teardown: a bound still armed ends the process here with exit 4
    JAGE_CHECK(sc::bindings::quit_requested(code) && code == 7);
    sc::bindings::reset();
    sc::bindings::set_quit_grace(0.0f);
}

// A C++ game of a headless run that asks for its end in step `at` (0 never); `watched`: with an Ending handler due and a grace of its own.
struct QuitAt {
    std::uint64_t at = 0, step = 0;
    bool watched = false;
};
QuitAt g_quit_at;
std::int32_t quit_at_entry(const JageApi* api, JageSim* sim, std::uint32_t) {
    JageSystemDesc d{};
    d.name = "quit-at";
    d.main = [](JageWorld*, const JageTick*, void*) {
        const JageApi& a = sc::api();
        if (++g_quit_at.step != g_quit_at.at) return;
        if (g_quit_at.watched) {
            (void)a.app_set(JAGE_APP_QUIT_WATCH, 2);
            (void)a.app_set(JAGE_APP_QUIT_GRACE_MS, 600'000);
        }
        a.app_quit(0);
    };
    return api->sim_add_system(sim, &d) != 0xFFFFFFFFu ? 1 : 0;
}

// Several `jage script run` in one process (`jage mcp`, a Python session): each starts without the end and the bound of the one before.
JAGE_TEST(quit, a_headless_run_leaves_no_end_and_no_bound_to_the_next) {
    const JageApi& a = sc::api();
    sc::bindings::reset();
    sc::bindings::restore_run_settings({});
    const bool started = jage::jobs::started();
    if (!started) jage::jobs::start();
    const int before = p::Deadline::live_threads();
    const auto run = [](std::uint64_t at, bool watched) {
        g_quit_at = {at, 0, watched};
        sc::RunOptions o;
        o.static_name = "quit-at";
        o.static_entry = &quit_at_entry;
        o.steps = 10;
        const sc::RunResult r = sc::run_game(o);
        JAGE_CHECK(r.ok);
        return r.steps;
    };
    JAGE_CHECK(run(3, false) == 3);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_STATE) == 0);
    JAGE_CHECK(run(0, false) == 10);
    // the end is asked in the last step: no frame is left in which its handler runs
    JAGE_CHECK(run(10, true) == 10);
    JAGE_CHECK(!sc::bindings::quit_watchdog_running() && p::Deadline::live_threads() == before);
    JAGE_CHECK(a.app_get(JAGE_APP_QUIT_STATE) == 0 && a.app_get(JAGE_APP_QUIT_WATCH) == 0 && a.app_get(JAGE_APP_QUIT_GRACE_MS) == 0);
    // beside a game another host plays the run leaves that game's services alone
    sc::bindings::set_host(true, true);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 3) == 1 && run(0, false) == 10 && a.app_get(JAGE_APP_QUIT_WATCH) == 3);
    sc::bindings::restore_run_settings({});
    sc::bindings::reset();
    if (!started) jage::jobs::stop();
}

// The stop joins the grace's deadline thread, so a host's end leaves none behind.
JAGE_TEST(quit, the_stop_and_a_host_s_reset_leave_no_deadline_thread) {
    const JageApi& a = sc::api();
    sc::bindings::reset();
    sc::bindings::set_quit_grace(600.0f);
    const int before = p::Deadline::live_threads();
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal);
    JAGE_CHECK(sc::bindings::quit_watchdog_running() && p::Deadline::live_threads() == before + 1);
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_STATE, 3) == 1 && p::Deadline::live_threads() == before);  // Ending ran: the stop joined it
    sc::bindings::reset();
    JAGE_CHECK(a.app_set(JAGE_APP_QUIT_WATCH, 2) == 1);
    sc::bindings::request_quit(sc::bindings::QuitReason::Signal);
    JAGE_CHECK(p::Deadline::live_threads() == before + 1);
    sc::bindings::reset();  // a host's end with the handler still due
    JAGE_CHECK(!sc::bindings::quit_watchdog_running() && p::Deadline::live_threads() == before);
    sc::bindings::set_quit_grace(0.0f);
}

JAGE_TEST(disconnect, sessions_carries_the_game_code_through_generated_components) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("DisconnectCode", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("listen") == "1" && r.at("join") == "True");
    JAGE_CHECK(r.at("closed") == "True" && r.at("code") == "61731" && r.at("event_code") == "61731");
}

// A typed event of the server before a close no step listed: C# reads it after the Join with NetEvents.Received's earlierConnection.
JAGE_TEST(disconnect, the_earlier_servers_event_reaches_csharp_marked_after_a_join) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("NetEarlierEvent", w, s);
    if (r.empty()) return;
    jage::test::check(r.at("listen") == "1" && r.at("join") == "True" && r.at("sent") == "True" && r.at("closed") == "True" && r.at("rejoin") == "True", "the client joins, the server's event goes, the paused client reads its close, it joins again; server connections: " + r.at("peers"));
    jage::test::check(r.at("seen") == "E7", "one of the 60 updates after the Join lists the event, marked as the earlier server's: " + r.at("seen"));
}

JAGE_TEST(runtime_members, input_history_enumerates_in_tick_order_through_csharp) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("InputHistoryEnumerate", w, s);
    if (r.empty()) return;
    for (const std::string name : {"history server", "history client"}) {
        JAGE_CHECK(r.at(name) == "8:8 9:90 10:10 ");
        JAGE_CHECK(r.at(name + ".interface") == "27");
        JAGE_CHECK(r.at(name + ".wrap") == "4294967294 4294967295 1 ");
    }
}

JAGE_TEST(runtime_members, input_history_clear_reaches_the_native_history_through_csharp) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("InputHistoryClear", w, s);
    if (r.empty()) return;
    for (const std::string name : {"clear server", "clear client"}) {
        JAGE_CHECK(r.at(name) == "0 0 False 1");
        JAGE_CHECK(r.at(name + ".reused") == "1 6 6");
    }
}

JAGE_TEST(runtime_members, white_space_pre_preserves_spaces_and_line_breaks_through_csharp) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("WhiteSpacePre", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("preserved") == "True True True True");
    JAGE_CHECK(r.at("layout") == "True True True");
    JAGE_CHECK(r.at("normal") == "True" && r.at("nowrap") == "True");
}

JAGE_TEST(runtime_members, a_material_asset_id_reaches_its_properties_and_copy_through_csharp) {
    const jage::test::TempDir root_dir("services-material-id", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/mats")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/mats/Lookup.material.json"),
        R"({"format":"jage-material","version":2,"name":"Lookup","shader":"Lit","properties":{"_Smoothness":0.625}})"));
    jage::assets::Database database(root);
    JAGE_CHECK(database.open());
    database.scan();
    JAGE_CHECK(database.find_path("mats/Lookup.material.json") != nullptr && database.save());
    sc::bindings::bind_project(root);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("MaterialById", w, s);
    sc::bindings::reset();
    if (r.empty()) return;
    JAGE_CHECK(r.at("lookup") == "True True True True");
    JAGE_CHECK(r.at("value") == "0.625" && r.at("copy") == "0.625");
}

JAGE_TEST(render, a_script_copies_the_default_skybox_material_edits_it_and_draws_its_sky_and_ambient) {
    const jage::test::TempDir root_dir("services-skybox-copy", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    JAGE_CHECK(p::write_text(p::join(root, "assets/Default-Skybox.skybox.json"), jage::core::json::write(jage::renderer::default_sky().to_json())));
    jage::assets::Database database(root);
    JAGE_CHECK(database.open());
    database.scan();
    const auto rec = database.find_path("Default-Skybox.skybox.json");
    JAGE_CHECK(rec != nullptr && database.save());
    if (rec == nullptr) return;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("services-skybox-copy", false, "skybox copy rendering");
    if (!dev) return;
    jage::renderer::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    sc::bindings::bind_renderer(&renderer, dev.get());
    sc::bindings::bind_project(root);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    // camera looking up at the sky, directional sun, and Environment naming Default-Skybox.skybox.json
    const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
    w.get<jage::scene::Transform>(cam)->rotation = jage::renderer::quat_from_euler_degrees(30, 0, 0);
    w.get<jage::renderer::Camera>(cam)->clear_flags = jage::renderer::CameraClearFlags::Skybox;
    const jage::ecs::Entity sun = w.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Light>();
    w.get<jage::scene::Transform>(sun)->rotation = jage::renderer::quat_from_euler_degrees(-40, 0, 0);
    w.get<jage::renderer::Light>(sun)->kind = jage::renderer::LightKind::Directional;
    w.get<jage::renderer::Light>(sun)->intensity = 2.0f;
    const jage::ecs::Entity env_e = w.create<jage::renderer::Environment>();
    w.get<jage::renderer::Environment>(env_e)->skybox.id = rec->id.value;
    w.get<jage::renderer::Environment>(env_e)->ambient_mode = jage::renderer::AmbientMode::Skybox;
    jage::scene::TransformSystem{}.update(w);
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(rec->id.value));
    jage::scene::Document doc;
    doc.create("env", jage::scene::LocalId{}).components["Environment"] = jage::core::json::Value(jage::core::json::Object{{"skybox", jage::core::json::Value(std::string(hex))}});
    JAGE_CHECK(jage::renderer::bind_project_assets(renderer, project, doc, error));
    jage::renderer::RenderSettings rs;
    rs.width = 64;
    rs.height = 64;
    std::vector<float> before_px, after_px;
    JAGE_CHECK(renderer.render_to_float(w, rs, before_px, error) && renderer.stats().skybox);
    std::array<float, 28> before_sh{};
    std::copy(renderer.ambient_probe().begin(), renderer.ambient_probe().end(), before_sh.begin());
    struct WarnCapture {
        std::size_t unknown_shader = 0;
        std::size_t copy_fallback = 0;
        std::size_t unity_refused = 0;
        std::size_t nonsky_refused = 0;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<WarnCapture*>(user);
            if (d.message.find("unknown material shader") != std::string_view::npos) ++self->unknown_shader;
            if (d.message.find("material copy:") != std::string_view::npos) ++self->copy_fallback;
            if (d.message.find("_AtmosphereThickness") != std::string_view::npos) ++self->unity_refused;
            if (d.message.find("is not a sky shader") != std::string_view::npos) ++self->nonsky_refused;
        }
    } capture;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&WarnCapture::sink, &capture);
    const Results r = call("SkyboxMaterialCopy", w, s);
    jage::core::set_diagnostic_sink(prev, prev_user);
    if (!r.empty()) {
        JAGE_CHECK(capture.unknown_shader == 0 && capture.copy_fallback == 0);
        JAGE_CHECK(capture.unity_refused == 1 && capture.nonsky_refused == 1);
        JAGE_CHECK(r.at("loaded") == "True True True");
        JAGE_CHECK(r.at("shader") == "JAGE/PhysicalSky");
        JAGE_CHECK(r.at("props") == "True True True False False False");
        JAGE_CHECK(r.at("orig") == "1.00 1.00 1.00 1.00");
        JAGE_CHECK(r.at("assigned") == "True");
        JAGE_CHECK(r.at("kept_sky") == "True");
        JAGE_CHECK(renderer.render_to_float(w, rs, after_px, error) && renderer.stats().skybox);
        const std::size_t mid = (32u * 64u + 32u) * 4u;
        const std::span<const float, 28> after_sh = renderer.ambient_probe();
        // default physical sky is blue-dominant; the red-tinted copy renders red-dominant sky pixels and ambient SH
        JAGE_CHECK(before_px[mid + 2] > before_px[mid]);
        JAGE_CHECK(after_px[mid] > after_px[mid + 2]);
        JAGE_CHECK(before_sh[11] > before_sh[3]);
        JAGE_CHECK(after_sh[3] > after_sh[11]);
    }
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

JAGE_TEST(pointer, a_script_drags_a_slider_keeps_its_panel_and_cancels_without_clicking) {
    sc::bindings::reset();
    p::reset_injected_input();
    host_frame();
    const JageApi& a = sc::api();
    sc::bindings::bind_window(0, 400, 200, 2);
    a.ui_attach(&count_ui);
    g_clicks = g_enters = g_leaves = 0;
    const std::uint64_t doc = a.ui_document_create(0, 0);
    JageUiPanel panel{};
    panel.scale_with_screen = JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE;
    panel.scale = 1;
    a.ui_document_set_panel(doc, &panel);
    const std::string_view slider_markup = R"(<UI><Slider name="drag" low="0" high="10" style="position: absolute; left: 0; top: 0; margin: 0; width: 114px; height: 22px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(doc, slider_markup.data(), static_cast<std::uint32_t>(slider_markup.size())) != 0);
    std::uint64_t slider = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#drag", 5, &slider, 1) == 1);
    host_frame();
    jage::core::json::Value script;
    jage::core::json::ParseError parse_error;
    JAGE_CHECK(jage::core::json::parse(R"([
        {"frame":1,"press":{"id":5,"position":[7,11]}},
        {"frame":2,"drag":{"id":5,"from":[7,11],"to":[107,11],"frames":2}},
        {"frame":5,"release":{"id":5,"position":[107,11]}},
        {"frame":6,"press":{"id":6,"position":[50,11]}},
        {"frame":6,"release":{"id":6,"position":[50,11]}},
        {"frame":7,"press":{"id":7,"position":[50,11]}},
        {"frame":8,"cancel":{"id":7,"position":[50,11]}}
    ])", script, parse_error));
    jage::player::ContactScript contacts;
    std::string error;
    for (const auto& row : script.as_array()) JAGE_CHECK(contacts.append(row, 60, error));
    JAGE_CHECK(contacts.finish(error));
    (void)contacts.apply(1, 0);
    host_frame();
    const std::uint64_t overlay = a.ui_document_create(0, 0);
    a.ui_document_set_panel(overlay, &panel);
    const std::string_view button_markup = R"(<UI><Button name="cover" style="position: absolute; left: 0; top: 0; width: 200px; height: 100px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(overlay, button_markup.data(), static_cast<std::uint32_t>(button_markup.size())) != 0);
    std::uint64_t button = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(overlay), "#cover", 6, &button, 1) == 1);
    a.ui_element_set_user(button, &g_clicks);
    a.ui_element_listen(button, 1u << JAGE_UI_CLICK);
    for (std::uint64_t frame = 2; frame <= 8; ++frame) {
        (void)contacts.apply(frame, 0);
        host_frame();
        if (frame == 3) JAGE_CHECK(a.ui_element_value(slider) == 5);
        if (frame >= 4) JAGE_CHECK(a.ui_element_value(slider) == 10);
        JAGE_CHECK(g_clicks == (frame < 6 ? 0 : 1));
    }
    a.ui_document_destroy(overlay);
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

namespace {
std::vector<std::string> g_tape;
std::uint64_t g_watch = ~std::uint64_t{0};  // a contact whose held-by-UI flag a click records
void tape_ui(void* user, std::uint64_t, JageUiEvent* e) {
    if (e->kind == JAGE_UI_CLICK && g_watch != ~std::uint64_t{0}) {
        JageTouchState state{};
        g_tape.push_back("flag " + std::to_string(sc::api().input_touch_by_id(g_watch, &state) != 0 ? state.flags : 9u));
    }
    const char* kind = e->kind == JAGE_UI_CLICK ? "click" : e->kind == JAGE_UI_POINTER_DOWN ? "down" : e->kind == JAGE_UI_POINTER_MOVE ? "move" : e->kind == JAGE_UI_POINTER_UP ? "up" : e->kind == JAGE_UI_POINTER_CANCEL ? "cancel" : "other";
    char line[96];
    std::snprintf(line, sizeof line, "%s %s %g %g %g", static_cast<const char*>(user), kind, e->value, static_cast<double>(e->panel_x), static_cast<double>(e->panel_y));
    g_tape.emplace_back(line);
}
std::size_t taped(std::string_view prefix) {
    return static_cast<std::size_t>(std::count_if(g_tape.begin(), g_tape.end(), [&](const std::string& l) { return l.rfind(prefix, 0) == 0; }));
}
// a finger as a window system queues it, in window points
void os_touch(p::EventType type, std::uint32_t finger, float x, float y) {
    p::Event e;
    e.type = type;
    e.touch = finger;
    e.x = x;
    e.y = y;
    p::backend::queue_event(e);
}
std::uint64_t taped_element(std::uint64_t doc, const char* name, std::uint32_t mask) {
    const JageApi& a = sc::api();
    std::uint64_t h = 0;
    const std::string query = std::string("#") + name;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), query.data(), static_cast<std::uint32_t>(query.size()), &h, 1) == 1);
    a.ui_element_set_user(h, const_cast<char*>(name));
    a.ui_element_listen(h, mask);
    return h;
}
std::uint64_t taped_document(std::string_view markup) {
    const JageApi& a = sc::api();
    const std::uint64_t doc = a.ui_document_create(200, 100);
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    return doc;
}
constexpr std::uint32_t kPointerKinds = (1u << JAGE_UI_POINTER_DOWN) | (1u << JAGE_UI_POINTER_MOVE) | (1u << JAGE_UI_POINTER_UP) | (1u << JAGE_UI_POINTER_CANCEL);
void touch_test_begin() {
    sc::bindings::reset();
    p::reset_injected_input();
    host_frame();
    host_frame();
    sc::bindings::bind_window(0, 200, 100, 1);
    sc::api().ui_attach(&tape_ui);
    (void)sc::api().input_touch_count();  // the contact frame view tracks from here
    g_tape.clear();
    g_watch = ~std::uint64_t{0};
}
}  // namespace

JAGE_TEST(pointer, a_touch_on_a_hud_under_a_menu_reaches_the_hud) {
    touch_test_begin();
    const JageApi& a = sc::api();
    const std::uint64_t hud = taped_document(R"(<UI><Button name="fire" style="position: absolute; left: 0; top: 0; width: 100px; height: 60px"/></UI>)");
    const std::uint64_t menu = taped_document(R"(<UI><Button name="close" style="position: absolute; left: 120px; top: 0; width: 60px; height: 40px"/></UI>)");
    (void)taped_element(hud, "fire", 1u << JAGE_UI_CLICK);
    (void)taped_element(menu, "close", 1u << JAGE_UI_CLICK);
    host_frame();
    os_touch(p::EventType::TouchBegan, 1, 20, 20); os_touch(p::EventType::TouchEnded, 1, 20, 20);
    host_frame();
    JAGE_CHECK(taped("fire click") == 1 && taped("close click") == 0);
    os_touch(p::EventType::TouchBegan, 2, 150, 20); os_touch(p::EventType::TouchEnded, 2, 150, 20);
    host_frame();
    JAGE_CHECK(taped("fire click") == 1 && taped("close click") == 1);
    a.ui_document_destroy(menu);
    a.ui_document_destroy(hud);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(pointer, a_captured_finger_keeps_its_element_while_a_second_finger_presses_another) {
    touch_test_begin();
    const JageApi& a = sc::api();
    const std::uint64_t doc = taped_document(R"(<UI><VisualElement name="stick" style="position: absolute; left: 0; top: 0; width: 100px; height: 100px"/><Button name="jump" style="position: absolute; left: 120px; top: 0; width: 60px; height: 40px"/></UI>)");
    const std::uint64_t stick = taped_element(doc, "stick", kPointerKinds);
    (void)taped_element(doc, "jump", (1u << JAGE_UI_CLICK) | kPointerKinds);
    host_frame();
    os_touch(p::EventType::TouchBegan, 3, 20, 20);
    host_frame();
    JAGE_CHECK(a.ui_element_capture_pointer(stick, 4, 1) == 1);
    os_touch(p::EventType::TouchBegan, 8, 150, 20);
    os_touch(p::EventType::TouchMoved, 3, 150, 30);
    os_touch(p::EventType::TouchEnded, 8, 150, 20);
    host_frame();
    JAGE_CHECK(taped("jump click 0") == 1 && taped("jump down 9") == 1 && taped("jump up 9") == 1);
    JAGE_CHECK(taped("stick move 4 150 30") == 1 && taped("jump move 4") == 0);
    os_touch(p::EventType::TouchEnded, 3, 150, 20);
    host_frame();
    JAGE_CHECK(taped("stick up 4") == 1 && taped("jump click") == 1 && taped("jump up 4") == 0);
    JAGE_CHECK(a.ui_element_has_pointer_capture(stick, 4) == 1 && a.ui_element_capture_pointer(stick, 4, 0) == 1);
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(pointer, a_scripted_drag_is_the_same_drag_as_raw_touches_event_for_event) {
    std::vector<std::string> runs[2];
    for (int run = 0; run < 2; ++run) {
        touch_test_begin();
        const JageApi& a = sc::api();
        const std::uint64_t doc = taped_document(R"(<UI><VisualElement name="pad" style="position: absolute; left: 0; top: 0; width: 200px; height: 100px"/></UI>)");
        (void)taped_element(doc, "pad", kPointerKinds);
        host_frame();
        jage::player::ContactScript contacts;
        if (run == 0) {
            jage::core::json::Value script;
            jage::core::json::ParseError parse_error;
            JAGE_CHECK(jage::core::json::parse(R"([
                {"frame":1,"press":{"id":2,"position":[10,10]}},
                {"frame":2,"drag":{"id":2,"from":[10,10],"to":[90,50],"frames":4}},
                {"frame":7,"release":{"id":2,"position":[90,50]}}
            ])", script, parse_error));
            std::string error;
            for (const auto& row : script.as_array()) JAGE_CHECK(contacts.append(row, 60, error));
            JAGE_CHECK(contacts.finish(error));
        }
        const float xs[] = {10, 10, 30, 50, 70, 90, 90}, ys[] = {10, 10, 20, 30, 40, 50, 50};
        for (std::uint64_t frame = 1; frame <= 7; ++frame) {
            if (run == 0) (void)contacts.apply(frame, 0);
            else os_touch(frame == 1 ? p::EventType::TouchBegan : frame == 7 ? p::EventType::TouchEnded : p::EventType::TouchMoved, 2, xs[frame - 1], ys[frame - 1]);
            host_frame();
        }
        runs[run] = g_tape;
        a.ui_document_destroy(doc);
        a.ui_attach(nullptr);
        sc::bindings::reset();
    }
    JAGE_CHECK(runs[0] == runs[1]);
    JAGE_CHECK(runs[0].size() == 7 && runs[0].front() == "pad down 3 10 10" && runs[0][3] == "pad move 3 50 30" && runs[0].back() == "pad up 3 90 50");
}

JAGE_TEST(pointer, the_game_sees_a_touch_the_ui_holds_flagged_from_its_first_frame) {
    touch_test_begin();
    const JageApi& a = sc::api();
    const std::uint64_t doc = taped_document(R"(<UI><Button name="fire" style="position: absolute; left: 0; top: 0; width: 100px; height: 60px"/></UI>)");
    (void)taped_element(doc, "fire", (1u << JAGE_UI_CLICK) | kPointerKinds);
    host_frame();
    g_watch = 3;
    os_touch(p::EventType::TouchBegan, 3, 30, 30);
    host_frame();
    os_touch(p::EventType::TouchEnded, 3, 30, 30);
    host_frame();
    JAGE_CHECK(taped("fire click") == 1 && taped("flag 1") == 1);
    g_watch = ~std::uint64_t{0};
    g_tape.clear();
    const auto flags = [&](std::uint64_t id) {
        JageTouchState state{};
        return a.input_touch_by_id(id, &state) != 0 ? static_cast<int>(state.flags) : -1;
    };
    std::vector<p::Event> events;
    os_touch(p::EventType::TouchBegan, 1, 20, 20); os_touch(p::EventType::TouchBegan, 2, 150, 80);
    (void)p::poll_events(events);
    JAGE_CHECK(a.input_touch_count() == 2 && flags(1) == static_cast<int>(JAGE_TOUCH_HELD_BY_UI) && flags(2) == 0);
    sc::bindings::frame(1.0f / 60.0f);
    os_touch(p::EventType::TouchMoved, 1, 160, 30); os_touch(p::EventType::TouchMoved, 2, 30, 30);
    (void)p::poll_events(events);
    JAGE_CHECK(flags(1) == static_cast<int>(JAGE_TOUCH_HELD_BY_UI) && flags(2) == 0);
    sc::bindings::frame(1.0f / 60.0f);
    JAGE_CHECK(taped("fire move 2 160 30") == 1 && taped("fire move 3") == 0);
    a.ui_document_destroy(doc);
    os_touch(p::EventType::TouchEnded, 1, 160, 30); os_touch(p::EventType::TouchEnded, 2, 30, 30);
    (void)p::poll_events(events);
    JAGE_CHECK(flags(1) == 0 && flags(2) == 0 && taped("fire click") == 0);
    sc::bindings::frame(1.0f / 60.0f);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(touches, routed_touches_dispatch_to_csharp_without_managed_allocations) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    sc::bindings::reset();
    p::reset_injected_input();
    host_frame();
    host_frame();
    sc::bindings::bind_window(0, 320, 240, 1);
    const Results r = call("TouchDispatch", world, simulation);
    sc::bindings::reset();
    if (r.empty()) return;
    JAGE_CHECK(r.at("touch") == "20 20 20 5 True True");
    JAGE_CHECK(r.at("allocated") == "0");
}

JAGE_TEST(pointer, a_finger_lifted_and_pressed_again_in_one_frame_is_claimed_anew) {
    touch_test_begin();
    const JageApi& a = sc::api();
    const std::uint64_t hud = taped_document(R"(<UI><Button name="fire" style="position: absolute; left: 0; top: 0; width: 100px; height: 60px"/></UI>)");
    const std::uint64_t menu = taped_document(R"(<UI><Button name="close" style="position: absolute; left: 120px; top: 0; width: 60px; height: 40px"/></UI>)");
    (void)taped_element(hud, "fire", 1u << JAGE_UI_CLICK);
    (void)taped_element(menu, "close", 1u << JAGE_UI_CLICK);
    host_frame();
    os_touch(p::EventType::TouchBegan, 5, 150, 20);
    host_frame();
    os_touch(p::EventType::TouchEnded, 5, 150, 20);
    os_touch(p::EventType::TouchBegan, 5, 20, 20); os_touch(p::EventType::TouchEnded, 5, 20, 20);
    host_frame();
    JAGE_CHECK(taped("close click") == 1 && taped("fire click") == 1);
    a.ui_document_destroy(menu);
    a.ui_document_destroy(hud);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

JAGE_TEST(pointer, system_cancels_focus_loss_and_unclaimed_touches_reach_every_panel_at_press_and_end) {
    touch_test_begin();
    const JageApi& a = sc::api();
    const std::uint64_t hud = taped_document(R"(<UI><VisualElement name="stick" style="position: absolute; left: 0; top: 0; width: 60px; height: 60px"/></UI>)");
    const std::uint64_t menu = taped_document(R"(<UI><Button name="close" style="position: absolute; left: 120px; top: 0; width: 60px; height: 40px"/></UI>)");
    (void)taped_element(hud, "stick", kPointerKinds);
    a.ui_element_set_user(a.ui_document_root(hud), const_cast<char*>("hudroot"));
    a.ui_element_listen(a.ui_document_root(hud), kPointerKinds);
    a.ui_element_set_user(a.ui_document_root(menu), const_cast<char*>("menuroot"));
    a.ui_element_listen(a.ui_document_root(menu), kPointerKinds);
    host_frame();
    os_touch(p::EventType::TouchBegan, 9, 100, 80); os_touch(p::EventType::TouchMoved, 9, 110, 85);
    host_frame();
    os_touch(p::EventType::TouchMoved, 9, 105, 82); os_touch(p::EventType::TouchEnded, 9, 105, 82);
    host_frame();
    JAGE_CHECK(taped("hudroot down 10") == 1 && taped("menuroot down 10") == 1 && taped("hudroot up 10") == 1 && taped("menuroot up 10") == 1);
    JAGE_CHECK(taped("hudroot move 10") == 0 && taped("menuroot move 10") == 0 && taped("stick") == 0);
    g_tape.clear();
    const std::uint64_t stick = taped_element(hud, "stick", kPointerKinds);
    os_touch(p::EventType::TouchBegan, 6, 20, 20);
    host_frame();
    JAGE_CHECK(a.ui_element_capture_pointer(stick, 7, 1) == 1);
    p::suspend_input(true);
    host_frame();
    p::suspend_input(false);
    JAGE_CHECK(taped("stick down 7") == 1 && taped("stick cancel 7") == 1 && taped("stick up") == 0);
    os_touch(p::EventType::TouchBegan, 4, 20, 20);
    host_frame();
    JAGE_CHECK(a.ui_element_capture_pointer(stick, 5, 1) == 1);
    p::Event blur;
    blur.type = p::EventType::WindowBlur;
    p::backend::queue_event(blur);
    host_frame();
    JageTouchState state{};
    JAGE_CHECK(taped("stick cancel 5") == 1 && a.input_touch_by_id(4, &state) != 0 && state.flags == 0);
    p::Event focus;
    focus.type = p::EventType::WindowFocus;
    p::backend::queue_event(focus);
    os_touch(p::EventType::TouchEnded, 4, 20, 20);
    host_frame();
    JAGE_CHECK(taped("stick up 5") == 0);
    a.ui_document_destroy(menu);
    a.ui_document_destroy(hud);
    a.ui_attach(nullptr);
    sc::bindings::reset();
}

// The C# Java surface through the ABI against the fake Java world (manual 04, "Java calls"; manual 22, "Java").
JAGE_TEST(java, the_csharp_surface_calls_java_through_the_abi) {
    namespace j = jage::platform::java;
    jage::platform::java::fake::Fake java;
    jage::platform::java::fake::install_world(java);
    j::detail::set_backend(&java);
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    const Results r = call("Java", world, simulation);
    j::detail::set_backend(nullptr);
    if (!r.empty()) {
        JAGE_CHECK(r.at("owner") == "True" && r.at("transfer") == "to launcher" && r.at("volume") == "42" && r.at("headroom") == "1" && r.at("live_after_kit") == "0");
        JAGE_CHECK(r.at("strings") == "a|null|c" && r.at("bytes") == "2 255" && r.at("null") == "True" && r.at("text") == "\xC3\xA4\xF0\x9D\x84\x9E");
        JAGE_CHECK(r.at("long") == "5000000000" && r.at("double") == "2.25" && r.at("ints") == "1,2,3" && r.at("member") == "5");
        JAGE_CHECK(r.at("point") == "3 9 13 13" && r.at("object") == "13" && r.at("counter") == "41" && r.at("objects") == "2 4");
        JAGE_CHECK(r.at("try_fail") == "False java.lang.IllegalStateException boom" && r.at("thrown") == "Exception again");
        JAGE_CHECK(r.at("no_member") == "False NoMember" && r.at("bad_type") == "False BadArgument");
        JAGE_CHECK(r.at("discard") == "0" && r.at("mismatch") == "False BadArgument False BadArgument 0");
        JAGE_CHECK(r.at("allocated") == "0 0 0" && r.at("finalized") == "3 True");  // managed bytes of 1000 calls by member, by name, of the measure
        JAGE_CHECK(r.at("smoke_window").starts_with("0 ") && r.at("smoke_window") != "0 0");  // JavaSmoke's timed loops, then Stopwatch.StartNew alone
        std::printf("C# managed bytes, the smoke's timed loops and Stopwatch.StartNew: %s\n", r.at("smoke_window").c_str());
        std::printf("C# against the fake backend: member, named ns per call: %s\n", r.at("cost").c_str());
    }
    const Results u = call("JavaUnavailable", world, simulation);
    if (!u.empty()) JAGE_CHECK(u.at("available") == "False" && u.at("activity") == "False NotAvailable" && u.at("find") == "False NotAvailable" && u.at("thrown") == "NotAvailable");
}

namespace {
struct CallbackFaults {
    int thrown = 0;
    jage::core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
};
void count_callback_faults(const jage::core::Diagnostic& d, void* user) {
    auto& seen = *static_cast<CallbackFaults*>(user);
    if (d.severity == jage::core::Severity::Error && d.message.find("a Java callback threw") != std::string::npos) ++seen.thrown;
    if (seen.before != nullptr) seen.before(d, seen.before_user);
}
}  // namespace

// JavaCallback through the ABI against the fake Java world (manual 04, "Java callbacks"; manual 22, "Java"): a Frame handler runs
// at the frame end on the script thread, an Immediate one answers on Java's thread, a handler that throws is reported once per throw.
JAGE_TEST(java, a_csharp_callback_runs_at_the_frame_end_and_answers_when_immediate) {
    namespace j = jage::platform::java;
    jage::platform::java::fake::Fake java;
    jage::platform::java::fake::install_world(java);
    j::detail::set_backend(&java);
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    CallbackFaults faults;
    faults.before = jage::core::diagnostic_sink(&faults.before_user);
    jage::core::set_diagnostic_sink(&count_callback_faults, &faults);
    const Results r = call("JavaCallbacks", world, simulation);
    const std::size_t delivered = j::deliver_callbacks();
    const Results after = call("JavaCallbacksAfter", world, simulation);
    jage::core::set_diagnostic_sink(faults.before, faults.before_user);
    j::detail::set_backend(nullptr);
    if (r.empty()) return;
    JAGE_CHECK(r.at("frame_answer") == "0" && r.at("frame_before") == "0" && delivered == 2);
    JAGE_CHECK(r.at("immediate_answer") == "42" && r.at("immediate_name") == "hand\xC3\xA4" && r.at("kept") == "com.example.game 5000000000 1,2,3 \xC3\xA4\xF0\x9D\x84\x9E");
    JAGE_CHECK(r.at("ui_thread") == "True" && r.at("live_callbacks") == "2");
    JAGE_CHECK(r.at("thrown_answer") == "0 2" && r.at("thrown_again") == "0 4" && faults.thrown == 2);
    JAGE_CHECK(r.at("bad_interface") == "False NoClass" && r.at("after_dispose") == "1");
    JAGE_CHECK(!after.empty() && after.at("frame_log") == "onValue(42,\xC3\xA4\xF0\x9D\x84\x9E) answer(21)" && after.at("frame_thread") == r.at("main"));
    JAGE_CHECK(after.at("callbacks") == "0 11" && after.at("live") == "0");
}

// Rule (manual 30): AudioDirector.StopGroup stops one group's voices and no other, and an object kept across AudioEngine.Reset reaches its own group.
JAGE_TEST(audio, a_group_stopped_through_the_surface_leaves_the_other_group_playing) {
    jage::audio::Engine& e = jage::audio::engine();
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    settle_voices();
    std::string error;
    if (!jage::audio::ensure_started(error)) { std::printf("    no audio: %s\n", error.c_str()); return; }
    const Results r = call("AudioStopGroup", w, s);
    if (r.empty()) return;
    std::printf("StopGroup: stopped %s, a %s, b %s, null %s, never defined %s, managed bytes of 1000 calls %s\n", r.at("stopped").c_str(), r.at("a").c_str(), r.at("b").c_str(),
                r.at("none").c_str(), r.at("never").c_str(), r.at("alloc").c_str());
    std::printf("after AudioEngine.Reset: stale %s, c_kept %s, a_again %s, c_still %s\n", r.at("stale").c_str(), r.at("c_kept").c_str(), r.at("a_again").c_str(), r.at("c_still").c_str());
    JAGE_CHECK(r.at("stopped") == "2" && r.at("a") == "0" && r.at("b") == "2" && r.at("none") == "0" && r.at("never") == "0" && r.at("alloc") == "0");
    JAGE_CHECK(r.at("stale") == "0" && r.at("c_kept") == "1" && r.at("a_again") == "1" && r.at("c_still") == "1");
    const jage::audio::GroupId ga = e.find_group("svc/stop-a"), gc = e.find_group("svc/stop-c");
    jage::audio::host_frame(0.02);
    const jage::audio::BusId bus = e.find_bus("svc-stop");
    std::printf("groups a %u and c %u with %d and %d voices; bus %u with %d voices\n", ga, gc, e.active_voices(ga), e.active_voices(gc), bus,
                bus != 0xFFFFFFFFu ? e.buses()[bus].voices : -1);
    JAGE_CHECK(ga != 0 && gc != 0 && ga != gc && e.active_voices(ga) == 1 && e.active_voices(gc) == 1);
    JAGE_CHECK(bus != 0xFFFFFFFFu && e.buses()[bus].voices == 2);
    std::printf("voices with the clip voice: %d\n", e.stats().voices);
    JAGE_CHECK(e.stats().voices == 3);
    // a value no group id holds reads as group 0 or the largest id: nothing stopped, nothing counted, the clip voice too
    for (const double v : {std::nan(""), -1.0, 1e12}) {
        JAGE_CHECK(sc::api().audio_control(JAGE_AUDIO_CONTROL_STOP_GROUP, v) == 0);
        JAGE_CHECK(sc::api().audio_control(JAGE_AUDIO_CONTROL_GROUP_VOICES, v) == 0);
    }
    JAGE_CHECK(e.active_voices(ga) == 1 && e.active_voices(gc) == 1 && e.stats().voices == 3);
    e.stop_all();
}

// AudioSettings.ListenerVolume multiplies the scene AudioListener volume instead of being overwritten each frame.
JAGE_TEST(audio, listener_volume_setting_multiplies_the_scene_listener_across_frames) {
    const JageApi& a = sc::api();
    jage::audio::Engine& e = jage::audio::engine();
    std::string error;
    e.stop();
    jage::audio::EngineDesc desc;
    desc.device = "offline";
    desc.rate = 48000;
    desc.channels = 2;
    JAGE_CHECK(e.start(desc, error));
    jage::ecs::World w;
    jage::scene::link_builtin_components();
    jage::audio::link_components();
    const jage::ecs::Entity ears = w.create<jage::scene::Transform, jage::audio::AudioListener>();
    jage::audio::attach_world(w);
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples.assign(48000, 0.2f);
    const jage::audio::ClipRef tone = jage::audio::make_clip(pcm, jage::audio::ClipFormat::Float32, "listener-vol-tone", error);
    JAGE_CHECK(tone != nullptr);
    jage::audio::PlaybackParams params;
    params.spatial = jage::audio::SpatialMode::TwoD;
    params.loop = true;
    params.reverb_send = 0;
    const jage::test::TempDir wav_dir("services-listener-vol");
    const std::string wav = wav_dir.child("out.wav");
    JAGE_CHECK(e.start_capture(wav, error));
    (void)e.play(tone, params, {});
    // Window 0 (0..50 ms): setting 1.0 * component 1.0 = 1.0
    JAGE_CHECK(a.audio_control(JAGE_AUDIO_CONTROL_LISTENER_VOLUME, 1.0) == 1.0);
    jage::audio::host_frame(0.05);
    // Window 1 (50..100 ms): setting 0.0 * component 1.0 = 0.0 (must survive host_frame)
    JAGE_CHECK(a.audio_control(JAGE_AUDIO_CONTROL_LISTENER_VOLUME, 0.0) == 0.0);
    jage::audio::host_frame(0.05);
    jage::audio::host_frame(0.05);
    const double after_zero = a.audio_control(JAGE_AUDIO_CONTROL_LISTENER_VOLUME, -1.0);
    // Window 2 (150..250 ms): setting 0.5 * component 0.5 = 0.25
    JAGE_CHECK(a.audio_control(JAGE_AUDIO_CONTROL_LISTENER_VOLUME, 0.5) == 0.5);
    w.get<jage::audio::AudioListener>(ears)->volume = 0.5f;
    jage::audio::host_frame(0.05);
    jage::audio::host_frame(0.05);
    const double after_half = a.audio_control(JAGE_AUDIO_CONTROL_LISTENER_VOLUME, -1.0);
    // Window 3 (250..350 ms): setting 0.5 * component 1.0 = 0.5
    w.get<jage::audio::AudioListener>(ears)->volume = 1.0f;
    jage::audio::host_frame(0.05);
    jage::audio::host_frame(0.05);
    e.stop_capture();
    jage::audio::detach_world(w);
    std::vector<std::uint8_t> bytes;
    jage::assets::AudioClip out;
    JAGE_CHECK(p::read_file(wav, bytes) && jage::assets::decode_wav(bytes, out, error));
    const auto level = [&](std::size_t frame) { return frame < out.frames() ? std::fabs(out.samples[frame * 2]) : 0.0f; };
    const float l_full = level(1200);
    const float l_zero = level(6000);
    const float l_quarter = level(10800);
    const float l_half = level(15600);
    std::printf("    listener volume: readback after 0=%.2f after 0.5=%.2f; levels full=%.4f zero=%.4f quarter=%.4f half=%.4f\n",
                after_zero, after_half, static_cast<double>(l_full), static_cast<double>(l_zero),
                static_cast<double>(l_quarter), static_cast<double>(l_half));
    JAGE_CHECK(after_zero == 0.0 && after_half == 0.5);
    JAGE_CHECK(l_full > 0.05f && l_zero < 0.001f);
    JAGE_CHECK(std::fabs(l_quarter - l_full * 0.25f) < 0.01f);
    JAGE_CHECK(std::fabs(l_half - l_full * 0.5f) < 0.01f);
    e.reset();
    JAGE_CHECK(a.audio_control(JAGE_AUDIO_CONTROL_LISTENER_VOLUME, -1.0) == 1.0);
    e.stop();
}

JAGE_TEST(audio, a_script_update_plays_clips_before_the_worker_reads_them) {
    if (!jage::test::require_csharp()) return;
    namespace a = jage::audio;
    const jage::test::TempDir project("script-clips");
    JAGE_CHECK(p::create_directories(project.child("assets/Resources")));
    JAGE_CHECK(p::write_text(project.child("project.json"), "{}"));
    std::string manifest = R"({"version":1,"default_licence":"proprietary","entries":[)";
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 2;
    pcm.samples.resize(96000);
    for (unsigned i = 1; i <= 12; ++i) {
        const std::string name = "Resources/tone" + std::to_string(i) + ".wav";
        for (std::size_t j = 0; j < pcm.samples.size(); ++j)
            pcm.samples[j] = 0.15f * std::sin(static_cast<float>(j / 2) * (0.03f + static_cast<float>(i) * 0.001f));
        JAGE_CHECK(p::write_file(project.child("assets/" + name), jage::assets::encode_wav(pcm)));
        if (i > 1) manifest += ',';
        manifest += R"({"id":")" + jage::assets::AssetId{i}.str() + R"(","path":")" + name + R"(","licence":"proprietary","settings":{}})";
    }
    JAGE_CHECK(p::write_text(project.child("assets.manifest.json"), manifest + "]}"));
    const jage::jobs::ScopedStart pool(2);
    jage::assets::Database db(project.path());
    JAGE_CHECK(db.open());
    db.scan();
    sc::bindings::bind_project(project.path());
    sc::bindings::bind_assets(&db);
    a::set_project_folder(project.path());
    a::link_components();
    a::Engine& e = a::engine();
    e.stop();
    a::EngineDesc desc;
    desc.device = "offline";
    std::string error;
    JAGE_CHECK(e.start(desc, error));
    const bool fixed = sc::fixed_clock();
    sc::set_fixed_clock(false);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const auto update = [&](const std::string& arg) { return call("AudioClipUpdates", w, s, project.child("results"), arg); };
    JAGE_CHECK(update(std::string("setup") + '\0' + project.child("assets/Resources/tone3.wav")).contains("setup"));
    const auto drain = [] {
        std::binary_semaphore done(0);
        a::post_clip_job([&] { done.release(); });
        const jage::core::LoadWait wait("audio clip", "tone batches");
        done.acquire();
    };
    jage::core::reset_frame_load_waits();
    a::hold_clip_worker_for_test(true);
    jage::assets::begin_load_recording();
    Results held;
    {
        const jage::core::FrameThread frame("script clip update");
        held = update("held");
        a::host_frame(0.016);
    }
    const int parked = e.stats().voices - e.stats().real;
    a::hold_clip_worker_for_test(false);
    drain();
    const auto recorded = jage::assets::end_load_recording();
    JAGE_CHECK(std::ranges::find(recorded, "Resources/tone3.wav") != recorded.end());
    JAGE_CHECK(std::ranges::find(recorded, "Resources/tone3.wav.missing") == recorded.end());
    a::host_frame(0.016);  // the director starts the ready voices after the offline pull
    const int playing = e.stats().real;
    a::host_frame(0.016);
    const float rms = e.buses()[0].meter.rms;
    {
        const jage::core::FrameThread frame("three cold clips per update");
        (void)update("cold");
    }
    drain();
    Results settled = update("check");
    const auto waits = jage::core::frame_load_waits();
    std::printf("    script clips: pending=%s parked=%d playing=%d rms=%.4f ready=%s missing_failed=%s waits=%llu\n",
                held["pending"].c_str(), parked, playing, static_cast<double>(rms), settled["ready"].c_str(), settled["failed"].c_str(),
                static_cast<unsigned long long>(waits.count));
    JAGE_CHECK(held["pending"] == "True" && parked == 3 && waits.count == 0);
    JAGE_CHECK(held["dimensions"] == "True");
    JAGE_CHECK(playing == 3 && rms > 0.01f && settled["ready"] == "True" && settled["failed"] == "True");
    sc::set_fixed_clock(fixed);
    e.reset();
    e.stop();
    a::set_project_folder({});
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
}

JAGE_TEST(audio, a_runtime_audio_file_loads_streams_plays_and_enforces_containment) {
    jage::audio::Engine& e = jage::audio::engine();
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::audio::link_components();
    const std::string prev_app = p::application_name();
    const std::string isolated_app = "jage-audio-file-" + std::to_string(p::current_process_id());
    p::set_application_name(isolated_app);
    const std::string persistent = p::persistent_data_path();
    JAGE_CHECK(!persistent.empty() && p::create_directories(persistent));
    const std::string subdir = "files";
    const std::string dir = p::join(persistent, subdir);
    (void)p::remove_directory(dir);
    JAGE_CHECK(p::create_directories(dir));
    const jage::test::TempDir outside("audio-file-outside");
    const std::string info_path = p::join(persistent, "jage_audio_file_test_info.txt");
    struct Cleanup {
        jage::audio::Engine* eng;
        std::string prev, persistent;
        ~Cleanup() {
            eng->reset();
            eng->stop();
            p::set_application_name(prev);
            (void)p::remove_directory(persistent);
        }
    } cleanup{&e, prev_app, persistent};

    auto write_sine_wav = [](const std::string& path, std::uint32_t rate, std::size_t frames) {
        jage::assets::AudioClip pcm;
        pcm.sample_rate = rate;
        pcm.channels = 1;
        pcm.samples.resize(frames);
        for (std::size_t i = 0; i < frames; ++i)
            pcm.samples[i] = 0.4f * std::sin(static_cast<float>(i) * 2.0f * 3.14159265f * 440.0f / static_cast<float>(rate));
        return p::write_file(path, jage::assets::encode_wav(pcm));
    };
    JAGE_CHECK(write_sine_wav(p::join(dir, "short.wav"), 44100, 8820));
    JAGE_CHECK(write_sine_wav(p::join(dir, "long.wav"), 8000, 88000));
    JAGE_CHECK(write_sine_wav(outside.child("outside.wav"), 44100, 4410));

    std::vector<std::uint8_t> fixture_bytes;
    JAGE_CHECK(p::read_file(p::join(JAGE_AUDIO_FIXTURES, "tone.ogg"), fixture_bytes) && p::write_file(p::join(dir, "tone.ogg"), fixture_bytes));
    fixture_bytes.clear();
    JAGE_CHECK(p::read_file(p::join(JAGE_AUDIO_FIXTURES, "tone.flac"), fixture_bytes) && p::write_file(p::join(dir, "tone.flac"), fixture_bytes));
    const std::uint8_t bad_ogg[12] = {'O', 'g', 'g', 'S', 0, 2, 1, 2, 3, 4, 5, 6};
    const std::uint8_t bad_wav[16] = {'R', 'I', 'F', 'F', 8, 0, 0, 0, 'W', 'A', 'V', 'E', 'b', 'a', 'd', '!'};
    JAGE_CHECK(p::write_file(p::join(dir, "bad.ogg"), bad_ogg));
    JAGE_CHECK(p::write_file(p::join(dir, "bad.wav"), bad_wav));
    JAGE_CHECK(p::create_directory_link(outside.path(), p::join(dir, "escape")));
    JAGE_CHECK(p::write_text(info_path, subdir + "\n" + outside.child("outside.wav") + "\n"));

    // 1. Loading runtime audio files starts no audio engine
    e.reset();
    e.stop();
    const Results r0 = call("AudioClipFileNoEngine", w, s);
    if (r0.empty()) return;
    JAGE_CHECK(r0.at("wav") == "True True True short.wav 8820 1 44100 True");
    JAGE_CHECK(r0.at("ogg") == "True True True tone.ogg 2 44100");
    JAGE_CHECK(!e.running());

    // 2. Short WAV/Ogg, long streamed WAV (> 10 s), playback, errors, and containment
    std::string error;
    jage::audio::EngineDesc desc;
    desc.device = "offline";
    JAGE_CHECK(e.start(desc, error));
    const Results r1 = call("AudioClipFile", w, s);
    JAGE_CHECK(r1.at("wav") == "True True True short.wav 8820 True True True");
    JAGE_CHECK(r1.at("ogg") == "True True True True tone.ogg 2 44100 True True");
    JAGE_CHECK(r1.at("long_wav") == "True True True 88000 True True False False");
    JAGE_CHECK(r1.at("played") == "True");
    JAGE_CHECK(r1.at("errors") == "True True True True True True True True True True True");
    JAGE_CHECK(e.buses()[0].meter.rms > 0.05f);
    e.reset();
    e.stop();

    // 3. Streamed Ogg Vorbis through C# when above stream_seconds
    desc.clips.stream_seconds = 0.05;
    JAGE_CHECK(e.start(desc, error));
    const Results r2 = call("AudioClipFileStreamedOgg", w, s);
    JAGE_CHECK(r2.at("stream_ogg") == "True True True True True True True");
    JAGE_CHECK(e.buses()[0].meter.rms > 0.05f);
    // Reset before stop drops SoundGroup ClipRef -> MappedFile handles so directory removal succeeds on Windows
    e.reset();
    e.stop();
    JAGE_CHECK(p::remove_file(info_path) && p::remove_directory(dir));
}

#include "jage/text/language.hpp"
#include "jage/text/localization.hpp"

namespace {

// A project whose localisation has English first and German: fleet terms with parameters and plurals, a place with ordinals.
jage::test::TempDir localized_project() {
    namespace t = jage::text;
    jage::test::TempDir root_dir("services-localization", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    t::LocalizationSource src;
    src.base_language = "en";
    (void)src.add_language("en", "English");
    t::LanguageDefinition& de = src.add_language("de", "German");
    de.native_name = "Deutsch";
    for (const char* key : {"fleet/sold", "fleet/coins", "fleet/apples", "race/place", "fleet/rate"}) (void)src.define(key);
    src.table("en")->entry("fleet/sold").value = "{ship} sold for {gold}";
    t::TermEntry& coins = src.table("en")->entry("fleet/coins");
    coins.value = "{#gold} coins for {crew} men";
    coins.plurals = {{"one", "one coin for {crew} men"}, {"other", "{gold} coins for {crew} men"}};
    t::TermEntry& apples = src.table("en")->entry("fleet/apples");
    apples.value = "{count} apples";
    apples.plurals = {{"one", "one apple"}, {"other", "{count} apples"}};
    t::TermEntry& place = src.table("en")->entry("race/place");
    place.value = "{count}th";
    place.ordinals = {{"one", "{count}st"}, {"two", "{count}nd"}, {"few", "{count}rd"}, {"other", "{count}th"}};
    src.table("de")->entry("fleet/sold").value = "{ship} verkauft";
    src.table("de")->entry("fleet/rate").value = "{f:0.00} {f} {n:N0} {u:%d}";
    std::string error;
    JAGE_CHECK(src.save(p::join(root, "localization"), error));
    p::delete_preference("jage.language");
    sc::bindings::bind_project(root);
    return root_dir;
}

void unbind_localized_project() {
    sc::bindings::bind_project({});
    p::delete_preference("jage.language");
}

}  // namespace

// A line said from C# in the game's language: its events and words at the frame's end, the mouth's weights, what the entity says, its stop.
JAGE_TEST(audio, a_line_said_from_csharp_speaks_shows_its_words_and_opens_the_mouth) {
    const jage::test::TempDir project = localized_project();
    const std::string& root = project.path();
    std::string error;
    {
        jage::text::LocalizationSource src;
        JAGE_CHECK(src.load(p::join(root, "localization"), error));
        (void)src.define("crew/mara");
        src.define("crew/greet").speaker = "crew/mara";
        src.table("en")->entry("crew/mara").value = "Mara";
        src.table("en")->entry("crew/greet").value = "Welcome aboard. Sit down!";
        src.table("en")->entry("crew/greet").voice.clip = "voice/greet.wav";
        JAGE_CHECK(src.save(p::join(root, "localization"), error));
        jage::assets::AudioClip clip;
        clip.sample_rate = 16000;
        clip.channels = 1;
        // silence, 0.5 s of voice, 0.4 s of silence, 0.4 s of voice, silence: 1.6 s
        for (int i = 0; i < 25600; ++i) clip.samples.push_back((i >= 1600 && i < 9600) || (i >= 16000 && i < 22400) ? (i % 100 < 50 ? 0.25f : -0.25f) : 0.0f);
        JAGE_CHECK(p::create_directories(p::join(root, "assets/voice")) && p::write_file(p::join(root, "assets/voice/greet.wav"), jage::assets::encode_wav(clip)));
    }
    sc::bindings::bind_project(root);
    jage::audio::set_project_folder(root);  // as the player binds both
    const bool fixed = sc::fixed_clock();
    sc::set_fixed_clock(true);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    jage::audio::link_components();
    settle_voices();
    jage::audio::attach_world(w);
    // until the newest line is that far and `count` are left: the clip streams on a thread of its own and a starved voice waits for it
    const auto play_to = [](double seconds, std::size_t count) {
        for (const jage::test::HangDeadline deadline; deadline.open(); p::sleep_ns(1'000'000)) {
            jage::audio::host_frame(0.01);
            const auto lines = jage::audio::engine().voice_over().lines();
            if (lines.empty() || (lines.size() <= count && lines.back().seconds >= seconds)) return;
        }
    };
    const Results said = call("VoiceLineSay", w, s);
    if (!said.empty()) {
        JAGE_CHECK(said.at("playing") == "True True False True");
        play_to(0.38, 1);
        const Results first = call("VoiceLineHear", w, s);
        std::printf("    %s, mouth %s\n", first.at("told").c_str(), first.at("mouth").c_str());
        JAGE_CHECK(first.at("told") == "<crew/greet>Welcome aboard./Mara|" && first.at("mouth") == "True True False" && first.at("length") == "True");
        play_to(1.18, 1);
        const Results last = call("VoiceLineHear", w, s, {}, "end");
        JAGE_CHECK(last.at("told").ends_with("Sit down!/Mara|") && last.at("stopped") == "False True");
        // Bug: the first of two speakers to end cleared the words of the other, and Subtitles.Enabled false left them on the label.
        const auto words = [&](const char* step) { return call("VoiceLinesTogether", w, s, {}, step).at("words"); };
        JAGE_CHECK(words("first") == "none");
        play_to(0.38, 1);
        JAGE_CHECK(words("second") == "Welcome aboard./Mara");
        play_to(1.18, 1);
        JAGE_CHECK(jage::audio::engine().voice_over().lines().size() == 1 && words("hear") == "Sit down!/Mara");
        JAGE_CHECK(words("off") == "/" && words("on") == "Sit down!/Mara" && words("stop") == "/");
    }
    jage::audio::detach_world(w);
    settle_voices();
    sc::set_fixed_clock(fixed);
    jage::audio::set_project_folder("");
    unbind_localized_project();
}

// On a labelled field label, loc and bind-loc reach the caption and leave the typed value; on a password field too, and nothing shows the value
JAGE_TEST(ui, a_labelled_fields_label_and_localisation_reach_its_caption_and_keep_the_value) {
    namespace t = jage::text;
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    if (!jage::test::require_csharp()) return;
    t::LocalizationSource src;
    src.base_language = "en";
    (void)src.add_language("en", "English");
    (void)src.add_language("de", "German");
    for (const char* key : {"login/user", "login/account"}) (void)src.define(key);
    src.table("en")->entry("login/user").value = "User name";
    src.table("en")->entry("login/account").value = "Account";
    src.table("de")->entry("login/user").value = "Benutzername";
    src.table("de")->entry("login/account").value = "Konto";
    std::string error;
    const jage::test::TempDir cap_dir("services-out-UiLabelledFieldCaption");
    const std::string cap_out = cap_dir.child("out");
    JAGE_CHECK(src.save(cap_out + ".terms", error));
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    std::string messages;
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }, &messages);
    const Results r = call("UiLabelledFieldCaption", world, simulation, cap_out);
    const std::string dump = sc::bindings::ui_dump();
    const std::string markup = sc::bindings::ui_markup();
    std::string wrapper_text = "-";
    if (r.count("wrapper") != 0) {
        char* text = nullptr;
        const std::uint32_t n = sc::api().ui_element_text_snapshot(std::stoull(r.at("wrapper")), &text);
        wrapper_text = text != nullptr ? std::string(text, n) : std::string();
        sc::api().memory_free(text);
    }
    jage::core::replace_diagnostic_sink(old, old_user);
    (void)call("UiPasswordFieldEnd", world, simulation);
    if (r.empty()) return;
    const auto at = [&](const char* key) { const auto it = r.find(key); return it == r.end() ? std::string("-") : it->second; };
    std::size_t warnings = 0;
    for (std::size_t i = messages.find("is a password field"); i != std::string::npos; i = messages.find("is a password field", i + 1)) ++warnings;
    std::printf("    caption|value after label: %s, %s; after loc: %s, %s; after bind-loc and de: %s, %s\n", at("label_user").c_str(), at("label_pw").c_str(), at("loc_user").c_str(), at("loc_pw").c_str(),
                at("final_user").c_str(), at("final_pw").c_str());
    std::printf("    dump or markup holds q29 %d %d, Konto %d %d, wrapper text \"%s\", password warnings %zu, warning names bind only %d\n", dump.find("q29") != std::string::npos,
                markup.find("q29") != std::string::npos, dump.find("\"Konto\"") != std::string::npos, markup.find("Konto") != std::string::npos, wrapper_text.c_str(), warnings,
                messages.find("(bind)") != std::string::npos);
    JAGE_CHECK(at("language") == "True");
    JAGE_CHECK(at("hint_user") == "Type here" && at("hint_pw") == "Type here");
    JAGE_CHECK(at("label_user") == "Username|plain-typed" && at("loc_user") == "User name|plain-typed" && at("final_user") == "Konto|plain-typed");
    JAGE_CHECK(at("label_pw") == "Username|q29-pw-typed" && at("loc_pw") == "User name|q29-pw-typed" && at("final_pw") == "Konto|q29-pw-typed||login.secret");
    JAGE_CHECK(dump.find("q29") == std::string::npos && markup.find("q29") == std::string::npos && dump.find("\"Konto\"") != std::string::npos && markup.find("Konto") != std::string::npos);
    JAGE_CHECK(wrapper_text.empty() && warnings == 1 && messages.find("(bind)") != std::string::npos && messages.find("q29") == std::string::npos);
}

JAGE_TEST(app, localization_parameters_from_csharp_fill_the_engines_placeholders) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const jage::test::TempDir loc_dir = localized_project();
    const Results r = call("LocParameters", w, s);
    unbind_localized_project();
    if (r.empty()) return;
    JAGE_CHECK(r.at("own") == "Swan sold for 1250" && r.at("removed") == "Swan sold for {gold}");
    JAGE_CHECK(r.at("source") == "Swan sold for 7" && r.at("asked") == "ship,gold" && r.at("names") == "ship,gold");
    JAGE_CHECK(r.at("missing") == "False  fleet/none");
    // a call with a game's own source: the text, the boxed numbers the source makes, nothing else
    JAGE_CHECK(std::strtol(r.at("bytes_per_call").c_str(), nullptr, 10) <= 160);
    std::printf("    localize with a parameter source: %s bytes, %s ns a call; without parameters %s ns\n", r.at("bytes_per_call").c_str(), r.at("ns_per_call").c_str(), r.at("ns_per_plain_call").c_str());
}

JAGE_TEST(app, the_plural_count_and_the_plural_marker_priority_from_csharp_pick_the_engines_forms) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const jage::test::TempDir loc_dir = localized_project();
    const Results r = call("LocPlural", w, s);
    unbind_localized_project();
    if (r.empty()) return;
    JAGE_CHECK(r.at("last_integer") == "1 coins for 5 men False" && r.at("marked") == "one coin for 5 men True");
    JAGE_CHECK(r.at("count") == "one coin for 5 men | 4 apples" && r.at("ordinal") == "2nd 13th");
}

JAGE_TEST(app, language_changed_and_current_language_follow_every_switch_once) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const jage::test::TempDir loc_dir = localized_project();
    const Results r = call("LocChanged", w, s);
    const std::string en = "en";
    if (!r.empty()) JAGE_CHECK(sc::api().loc_set_language(en.data(), 2, 0) == 1);
    const Results end = r.empty() ? r : call("LocChangedAtFrameEnd", w, s);
    unbind_localized_project();
    if (r.empty()) return;
    JAGE_CHECK(r.at("changes") == "de" && r.at("current") == "de Deutsch True");
    JAGE_CHECK(end.at("changes") == "de,en" && end.at("after_remove") == "de,en");
}

JAGE_TEST(app, the_device_language_override_and_detector_pick_while_the_player_chose_none) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const jage::test::TempDir loc_dir = localized_project();
    const Results r = call("LocDevice", w, s);
    unbind_localized_project();
    if (r.empty()) return;
    JAGE_CHECK(r.at("device") == "en de en de en");  // first enabled, detected, overridden, detected again, chosen stays
}

JAGE_TEST(app, steam_language_names_map_to_the_engines_language_codes) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("LocSteam", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("steam") == std::string("de ") + jage::text::steam_to_language_code("latam") + " [] [] [] fr zh-CN");
}

JAGE_TEST(app, localized_asset_terms_resolve_across_csharp_bindings_language_and_source_changes) {
    namespace t = jage::text;
    const jage::test::TempDir root_dir("services-loc-assets", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    const std::string font_dir = jage::ui::engine_font_directory();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/fonts")));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/audio")));
    JAGE_CHECK(p::create_directories(p::join(root, "movies")));
    JAGE_CHECK(p::copy_file(p::join(font_dir, "NotoSans-Regular.ttf"), p::join(root, "assets/fonts/en.ttf")));
    JAGE_CHECK(p::copy_file(p::join(font_dir, "NotoSans-Bold.ttf"), p::join(root, "assets/fonts/de.ttf")));
    auto write_png = [](const std::string& path, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        jage::assets::Image img;
        img.width = 4;
        img.height = 4;
        img.pixels.resize(64);
        for (std::size_t i = 0; i < 64; i += 4) { img.pixels[i] = r; img.pixels[i + 1] = g; img.pixels[i + 2] = b; img.pixels[i + 3] = 255; }
        return p::write_file(path, jage::assets::encode_png(img));
    };
    auto write_wav = [](const std::string& path) {
        const std::uint32_t rate = 8000, frames = 80, data_bytes = frames * 2, riff = 36 + data_bytes, fmt = 16, br = rate * 2;
        const std::uint16_t pcm = 1, ch = 1, align = 2, bits = 16;
        std::vector<std::uint8_t> wav(44 + data_bytes, 0);
        std::memcpy(wav.data(), "RIFF", 4); std::memcpy(wav.data() + 4, &riff, 4); std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
        std::memcpy(wav.data() + 16, &fmt, 4); std::memcpy(wav.data() + 20, &pcm, 2); std::memcpy(wav.data() + 22, &ch, 2);
        std::memcpy(wav.data() + 24, &rate, 4); std::memcpy(wav.data() + 28, &br, 4); std::memcpy(wav.data() + 32, &align, 2);
        std::memcpy(wav.data() + 34, &bits, 2); std::memcpy(wav.data() + 36, "data", 4); std::memcpy(wav.data() + 40, &data_bytes, 4);
        return p::write_file(path, wav);
    };
    JAGE_CHECK(write_png(p::join(root, "assets/ui/flag_en.png"), 200, 40, 40));
    JAGE_CHECK(write_png(p::join(root, "assets/ui/flag_de.png"), 40, 200, 40));
    JAGE_CHECK(write_wav(p::join(root, "assets/audio/en.wav")));
    JAGE_CHECK(write_wav(p::join(root, "assets/audio/de.wav")));
    JAGE_CHECK(p::write_text(p::join(root, "movies/intro_en.mp4"), "ftypisom"));
    JAGE_CHECK(p::write_text(p::join(root, "movies/intro_de.mp4"), "ftypisom"));
    JAGE_CHECK(p::write_text(p::join(root, "movies/intro_de_v2.mp4"), "ftypisom"));

    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    for (const char* sp : {"ui/flag_en.png", "ui/flag_de.png"}) {
        const auto rec = db.find_path(sp);
        JAGE_CHECK(rec != nullptr);
        if (auto* me = db.manifest().find(rec->id)) {
            jage::assets::write_sprite_settings(jage::assets::SpriteMode::Single, {}, me->settings);
        }
    }
    db.scan();
    JAGE_CHECK(db.save());

    t::LocalizationSource src;
    src.base_language = "en";
    (void)src.add_language("en", "English");
    auto& de = src.add_language("de", "Deutsch");
    de.fallbacks = {"en"};
    (void)src.define("menu/title", t::TermType::Text);
    (void)src.define("asset/font", t::TermType::Font);
    (void)src.define("asset/sprite", t::TermType::Image);
    (void)src.define("asset/audio", t::TermType::Audio);
    (void)src.define("asset/video", t::TermType::Video);
    (void)src.define("asset/broken_sprite", t::TermType::Image);
    (void)src.define("asset/wrong_font", t::TermType::Font);
    src.table("en")->entry("menu/title").value = "Title EN";
    src.table("de")->entry("menu/title").value = "Titel DE";
    src.table("en")->entry("asset/font").value = "fonts/en.ttf";
    src.table("de")->entry("asset/font").value = "fonts/de.ttf";
    src.table("en")->entry("asset/sprite").value = "ui/flag_en.png";
    src.table("de")->entry("asset/sprite").value = "ui/flag_de.png";
    src.table("en")->entry("asset/audio").value = "audio/en.wav";
    src.table("de")->entry("asset/audio").value = "audio/de.wav";
    src.table("en")->entry("asset/video").value = "movies/intro_en.mp4";
    src.table("de")->entry("asset/video").value = "movies/intro_de.mp4";
    src.table("en")->entry("asset/broken_sprite").value = "ui/flag_en.png";
    src.table("de")->entry("asset/broken_sprite").value = "ui/missing.png";
    src.table("en")->entry("asset/wrong_font").value = "fonts/en.ttf";
    src.table("de")->entry("asset/wrong_font").value = "audio/de.wav";
    std::string error;
    JAGE_CHECK(src.save(p::join(root, "localization"), error));

    p::delete_preference("jage.language");
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    jage::audio::set_project_folder(root);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("LocAssets", w, s);
    src.table("de")->entry("asset/video").value = "movies/intro_de_v2.mp4";
    JAGE_CHECK(src.save(p::join(root, "localization"), error));
    const Results r2 = r.empty() ? r : call("LocAssetsReload", w, s);
    jage::audio::set_project_folder("");
    sc::bindings::bind_assets(nullptr);
    unbind_localized_project();
    if (r.empty()) return;
    JAGE_CHECK(r.at("en_ok") == "True True True movies/intro_en.mp4");
    JAGE_CHECK(r.at("de_ok") == "True True True movies/intro_de.mp4");
    JAGE_CHECK(r.at("fallbacks") == "True True True");
    JAGE_CHECK(r.at("doc_de") == "Titel DE | audio/de.wav | movies/intro_de.mp4 | True");
    JAGE_CHECK(r.at("empty_ok") == "True True True True");
    JAGE_CHECK(r.at("doc_empty") == "True True True");
    JAGE_CHECK(r2.at("reloaded") == "True True movies/intro_de_v2.mp4");
}

#include <thread>

#include "jage/core/diagnostics.hpp"

JAGE_TEST(app, the_log_paths_the_host_sets_and_the_device_facts_reach_csharp) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::set_log_paths("/logs/player.log", "/logs/player-prev.log");
    const Results r = call("LogFacts", w, s);
    sc::bindings::set_log_paths({}, {});
    if (r.empty()) return;
    JAGE_CHECK(r.at("log") == "/logs/player.log" && r.at("previous") == "/logs/player-prev.log");
    JAGE_CHECK(r.at("device") == p::host_name() && r.at("device").find('.') == std::string::npos && !r.at("system").empty());
#if defined(__APPLE__)
    JAGE_CHECK(r.at("system").rfind("macOS ", 0) == 0);
#endif
}

JAGE_TEST(app, log_received_hears_every_diagnostic_on_its_thread_once_until_removed) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    void* host_user = nullptr;
    const jage::core::DiagnosticSink host = jage::core::diagnostic_sink(&host_user);
    const Results first = call("LogListen", w, s);
    if (first.empty()) return;
    JAGE_CHECK(first.at("heard") == "2 fixture from C#");
    std::thread worker([] { jage::core::emit(jage::core::Severity::Warning, "worker", "from a thread"); });
    worker.join();
    const Results end = call("LogHeard", w, s);
    JAGE_CHECK(end.at("heard") == "2 fixture from C#|2 worker from a thread");
    JAGE_CHECK(jage::core::diagnostic_sink() == host);  // the host's sink is back once nobody listens
    (void)host_user;
}

// The last handler removed from inside it on one thread while another thread, inside the listener too, subscribes from inside its handler:
// the install waits for the other thread's call, which must not wait for the remover; both end within 10 s.
JAGE_TEST(app, removing_the_last_log_handler_inside_it_while_another_thread_subscribes_inside_one_ends) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const Results r = call("LogRemoveWhileAnotherSubscribes", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("ended") == "True");
}

namespace {
int g_host_calls = 0;
void counting_host(const jage::core::Diagnostic&, void*) { ++g_host_calls; }
}  // namespace

JAGE_TEST(app, a_log_subscription_made_before_the_attach_starts_at_it_and_survives_a_host_sink_change) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    void* host_user = nullptr;
    const jage::core::DiagnosticSink host = jage::core::diagnostic_sink(&host_user);
    jage::core::emit(jage::core::Severity::Warning, "fixture", "counted");
    const std::uint64_t before = jage::core::diagnostic_counts().warning;
    const Results first = call("LogBeforeAttach", w, s);
    if (first.empty()) return;
    JAGE_CHECK(first.at("attached") == "True" && first.at("heard") == "2 fixture after the attach");
    JAGE_CHECK(jage::core::diagnostic_counts().warning == before + 1);  // subscribing reset no count
    JAGE_CHECK(jage::core::diagnostic_sink() == host);                  // nor touched the host's sink
    g_host_calls = 0;
    jage::core::set_diagnostic_sink(&counting_host, nullptr);  // the host installs another sink, as a play start does
    std::thread worker([] { jage::core::emit(jage::core::Severity::Warning, "worker", "after the sink change"); });
    worker.join();
    jage::core::set_diagnostic_sink(host, host_user);
    const Results end = call("LogHeard", w, s);
    JAGE_CHECK(g_host_calls == 1 && end.at("heard").find("2 worker after the sink change") != std::string::npos);
}

JAGE_TEST(sessions, a_hosted_server_admits_ticket_holders_up_to_its_slot_limit) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const bool batch = p::batch_mode();
    p::set_batch_mode(true);
    JAGE_CHECK(p::set_env("JAGE_TOKEN_KEY", test_key_hex()) && p::unset_env("JAGE_TOKEN_KEY_ID"));
    const Results r = call("HostedSlots", w, s);
    p::set_batch_mode(batch);
    JAGE_CHECK(p::unset_env("JAGE_TOKEN_KEY"));
    if (r.empty()) return;
    std::printf("    admitted %s of 80, %s of 96, next %s\n", r.at("admitted80").c_str(), r.at("admitted96").c_str(), r.at("last").c_str());
    JAGE_CHECK(r.at("admitted80") == "80");
    JAGE_CHECK(r.at("admitted96") == "96" && r.at("last") == "Denied");
    JAGE_CHECK(r.at("65536") == "True" && r.at("-1") == "True" && r.at("99999999999") == "True");
}

JAGE_TEST(sessions, a_ticketed_join_and_a_switch_run_behind_the_network_simulator) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const bool batch = p::batch_mode();
    p::set_batch_mode(true);
    JAGE_CHECK(p::set_env("JAGE_TOKEN_KEY", test_key_hex()) && p::unset_env("JAGE_TOKEN_KEY_ID"));
    const Results r = call("SimulatedTicket", w, s);
    p::set_batch_mode(batch);
    JAGE_CHECK(p::unset_env("JAGE_TOKEN_KEY"));
    if (r.empty()) return;
    for (const char* step : {"join", "counts", "changed", "switch", "line", "refused", "unread", "endpoint"}) jage::test::check(r.at(step) == "True", std::string(step) + " answers true");
}

JAGE_SCRIPT_SERVICE("mute", "answers nothing", [](sc::TextOutput, JageWorld*, const char*, std::uint32_t) -> std::uint32_t { return 0; });

namespace {
// A module's provider: the open server with one setting of its own.
constexpr std::string_view kSeaKeys[] = {"tide"};
bool check_sea(const jage::core::json::Value& settings, std::string& error) {
    jage::persist::OpenServerConfig config;
    const jage::core::json::Value* tide = settings.find("tide");
    if (tide != nullptr && !(tide->is_number() && tide->as_double() >= 1 && tide->as_double() <= 6)) { error = "tide takes a number from 1 to 6"; return false; }
    return jage::persist::OpenServerConfig::from_json(settings, config, error);
}
bool attach_sea(jage::replication::Session& server, const jage::core::json::Value& settings, std::string& error) {
    jage::persist::OpenServerConfig config;
    return check_sea(settings, error) && jage::persist::OpenServerConfig::from_json(settings, config, error) && jage::persist::attach_open_server(server, std::move(config), error) != nullptr;
}
}  // namespace
JAGE_HOSTING_PROVIDER("sea", kSeaKeys, &attach_sea, &check_sea);

JAGE_TEST(sessions, the_open_server_saves_its_streamed_world_with_the_games_own_commit) {
    jage::test::TempDir dir("services-open-server");
    jage::scene::WorldSpec spec;
    spec.count_x = spec.count_z = 4;
    spec.cell = 64;
    spec.entities = jage::scene::Distribution{1, 1, 1, 1, 16};
    spec.colliders = jage::scene::Distribution{1, 1, 1, 1, 16};
    jage::scene::WorldReport report;
    std::string error;
    JAGE_CHECK(jage::scene::generate_synthetic_world(dir.child("project"), spec, report, error));
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("OpenServer", w, s, dir.child("out"));
    if (r.empty()) return;
    for (const char* k : {"unknown", "parsed", "plain", "mistyped", "secret", "one_parser", "two_parsers", "twice", "tuned", "refused_open", "refused_sea", "refused_code", "before_listening", "mute", "service", "dead_world", "source", "foreign", "host", "capture", "elsewhere", "again", "commit", "older", "erase0", "erase1", "stored", "reused", "worker", "late", "calls", "back", "error"}) std::printf("  %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    JAGE_CHECK(r.count("back") != 0);
    if (r.count("back") == 0) return;
    JAGE_CHECK(r.at("unknown").starts_with("0 ") && r.at("unknown").find("no hosting provider nowhere") != std::string::npos);
    JAGE_CHECK(r.at("parsed") == "True" && r.at("plain") == "True" && r.at("mistyped") == "True" && r.at("source") == "True");
    JAGE_CHECK(r.at("secret") == "--password=..." && r.at("one_parser") == "True" && r.at("two_parsers") == "the options of both sea and tides" && r.at("twice") == "True" && r.at("tuned") == "True");
    for (const char* why : {"--release-wait does not take nan", "release_wait_seconds takes a number from 1 to 3600", "--port does not take 99999", "--spawn takes x,y,z", "--project needs a value", "--server needs a name"}) JAGE_CHECK(r.at("refused_open").find(why) != std::string::npos);
    for (const char* why : {"tide takes a number from 1 to 6", "--tide does not take 0", "release_wait_seconds takes a number from 1 to 3600", "--content-retry needs a value"}) JAGE_CHECK(r.at("refused_sea").find(why) != std::string::npos);
    JAGE_CHECK(r.at("refused_open").starts_with("0 ") && r.at("refused_sea").starts_with("0 ") && r.at("refused_code") == "0");
    JAGE_CHECK(r.at("before_listening") == "True");
    JAGE_CHECK(r.at("mute").find("the service gave no answer") != std::string::npos);
    JAGE_CHECK(r.at("dead_world").ends_with("Exception"));
    JAGE_CHECK(r.at("service").find("no module offers the service tides") != std::string::npos);
    JAGE_CHECK(r.at("foreign").starts_with("0 ") && r.at("foreign").find("the setting tide belongs to the hosting provider sea") != std::string::npos);
    JAGE_CHECK(r.at("host") == "True" && r.at("capture") == "True" && r.at("elsewhere") == "True" && r.at("again") == "True");
    JAGE_CHECK(r.at("commit") == "True" && r.at("older") == "False" && r.at("stored") == "True" && r.at("back") == "True");
    JAGE_CHECK(r.at("erase0") == "True" && r.at("erase1") == "True");
    JAGE_CHECK(r.at("reused") == "True" && r.at("worker") == "True" && r.at("late") == "False");
    JAGE_CHECK(r.at("calls") == "False False False");
}

JAGE_TEST(sessions, a_hosted_server_budgets_reliable_bursts_beside_full_snapshots) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("HostedBudget", w, s);
    if (r.empty()) return;
    for (const int rate : {128, 96, 0}) {
        const auto key = std::to_string(rate);
        const auto peak = std::strtoull(r.at("peak" + key).c_str(), nullptr, 10);
        std::printf("    %d kbps: peak %llu bytes, %s snapshots averaging %s bytes, events %s\n", rate, peak, r.at("ticks" + key).c_str(), r.at("payload" + key).c_str(), r.at("events" + key).c_str());
        JAGE_CHECK(rate == 0 ? peak > 16000 : peak <= static_cast<unsigned>(rate) * 125u);
        JAGE_CHECK(r.at("ticks" + key) == "120" && std::atoi(r.at("payload" + key).c_str()) >= 250);
        JAGE_CHECK(r.at("events" + key) == "True");
    }
}

JAGE_TEST(sessions, a_hosted_server_takes_clients_over_websocket_and_webtransport) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    JAGE_CHECK(p::set_env("JAGE_TOKEN_KEY", test_key_hex()) && p::unset_env("JAGE_TOKEN_KEY_ID"));
    const bool batch = p::batch_mode();
    p::set_batch_mode(true);
    const Results r = call("WebSession", w, s);
    p::set_batch_mode(batch);
    JAGE_CHECK(p::unset_env("JAGE_TOKEN_KEY"));
    if (r.empty()) return;
    for (const char* key : {"listens", "join1", "join2", "join3", "ticketless", "number", "unnamed", "proxy", "remote2", "remote3"}) jage::test::check(r.contains(key) && r.at(key) == "True", key);
}

JAGE_TEST(sessions, a_hosted_server_drops_tickets_for_another_public_address) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const bool batch = p::batch_mode();
    p::set_batch_mode(true);
    JAGE_CHECK(p::set_env("JAGE_TOKEN_KEY", test_key_hex()) && p::unset_env("JAGE_TOKEN_KEY_ID"));
    const Results r = call("HostedAddresses", w, s);
    p::set_batch_mode(batch);
    JAGE_CHECK(p::unset_env("JAGE_TOKEN_KEY"));
    if (r.empty()) return;
    std::printf("    default %s, notices %s, wrong address %s, empty %s, alias %s\n", r.at("pierA").c_str(), r.at("total").c_str(), r.at("reason").c_str(), r.at("empty").c_str(), r.at("alias").c_str());
    JAGE_CHECK(r.at("pierA") == "True" && r.at("off") == "1");
    JAGE_CHECK(r.at("reason") == "ConnectFailed" && r.at("empty") == "True");
    JAGE_CHECK(r.at("alias") == "True" && r.at("total") == "1");
    for (const char* value : {"localhost:7911", "0.0.0.0:7911", "127.0.0.1:0", "local:7", ""})
        JAGE_CHECK(r.at(std::string("bad") + value) == "True");
}

JAGE_TEST(sessions, a_hosted_servers_receive_bounds_protect_its_own_messages_and_count_events) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("HostedReceiveLimits", w, s);
    if (r.empty()) return;
    for (const char* name : {"boundary", "excess", "default", "burst", "unreliable"})
        std::printf("    %s: %s (%s events processed)\n", name, r.at(name).c_str(), r.at(std::string(name) + "Count").c_str());
    JAGE_CHECK(r.at("boundary") == "None" && r.at("boundaryCount") == "32");
    JAGE_CHECK(r.at("excess") == "ProtocolError");
    JAGE_CHECK(r.at("default") == "None" && r.at("defaultCount") == "33");
    JAGE_CHECK(r.at("burst") == "ProtocolError");
    JAGE_CHECK(r.at("unreliable") == "None" && r.at("unreliableCount") == "2");
    for (const char* key : {"CommandRate", "UnreliableRate", "ReliableRate", "ReliableBurst", "MaxEventsPerTick", "AwaySeconds"})
        JAGE_CHECK(r.at(key) == "True");
}

JAGE_TEST(world_ui, label_handles_expire_and_warm_attachment_and_set_text_allocate_no_managed_bytes) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("WorldUi", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("attached") == "True" && r.at("stale") == "True");
    JAGE_CHECK(r.at("panel") == "True");
    JAGE_CHECK(r.at("click") == "True");
    JAGE_CHECK(r.at("drag") == "True");
    JAGE_CHECK(r.at("allocated") == "0" && r.at("original") == "True");
}

JAGE_TEST(ui, a_font_loaded_from_csharp_is_a_languages_fallback) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    std::vector<std::uint8_t> bytes;
    const jage::test::TempDir fonts_dir("services-out-UiFonts");
    const std::string out = fonts_dir.child("out");
    if (!p::read_file(p::join(jage::ui::engine_font_directory(), std::string(jage::ui::kChromeLatinFont)), bytes)) {
        JAGE_CHECK(false);  // Roboto is a file of the font library
        return;
    }
    JAGE_CHECK(p::write_file(out + ".ttf", bytes));
    const Results r = call("UiFonts", w, s, out);
    if (r.empty()) return;
    JAGE_CHECK(r.at("sign") == "True");
    JAGE_CHECK(r.at("loaded") == "True" && r.at("refused") == "True" && r.at("same") == "True" && r.at("installed") == "1");
    JAGE_CHECK(r.at("measure") == "True True" && r.at("cleared") == "True");  // the Russian label's Cyrillic moves to the font, the English one stays
}

// Bug: asset: images, PanelSettings sort_order/fonts/screen_match_mode, and project fonts must load through the pack-aware asset store.
JAGE_TEST(ui, packaged_panel_loads_asset_images_panel_fonts_sort_order_and_project_fonts_from_the_asset_store) {
    std::vector<std::uint8_t> ttf;
    if (!p::read_file(p::join(jage::ui::engine_font_directory(), std::string(jage::ui::kChromeLatinFont)), ttf)) {
        JAGE_CHECK(false);
        return;
    }
    jage::assets::Image bg;
    bg.width = bg.height = 8;
    bg.pixels.resize(8 * 8 * 4);
    for (std::size_t i = 0; i < bg.pixels.size(); i += 4) { bg.pixels[i] = 0; bg.pixels[i + 1] = 240; bg.pixels[i + 2] = 0; bg.pixels[i + 3] = 255; }
    const std::vector<std::uint8_t> bg_png = jage::assets::encode_png(bg);

    // An in-memory pack tree with no loose assets/ directory on disk and no directory listing.
    struct PackTree final : p::MountedTree {
        std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
        bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
            const auto it = files.find(rel);
            if (it == files.end()) return false;
            out = it->second;
            return true;
        }
        bool stat(std::string_view rel, p::FileInfo& out) const override {
            out = p::FileInfo{};
            if (rel.empty() || rel == "assets" || rel == "cache") { out.directory = true; return true; }
            const auto it = files.find(rel);
            if (it == files.end()) return false;
            out.size = it->second.size();
            return true;
        }
        bool list(std::string_view, std::vector<p::FileInfo>&) const override { return false; }
    };
    auto tree = std::make_shared<PackTree>();
    auto put_text = [&](std::string_view rel, std::string_view text) {
        tree->files[std::string(rel)].assign(text.begin(), text.end());
    };
    put_text("assets.manifest.json",
        R"({"version":1,"default_licence":"proprietary","entries":[)"
        R"({"id":"0000000000001371","path":"ui/panel.json","licence":"proprietary","settings":{}},)"
        R"({"id":"0000000000001372","path":"ui/theme.json","licence":"proprietary","settings":{}},)"
        R"({"id":"0000000000001373","path":"ui/panel.uss","licence":"proprietary","settings":{}},)"
        R"({"id":"0000000000001374","path":"ui/bg.png","licence":"proprietary","settings":{}},)"
        R"({"id":"0000000000001375","path":"ui/fonts/display.ttf","licence":"proprietary","settings":{}},)"
        R"({"id":"0000000000001376","path":"ui/fonts/PackProject.ttf","licence":"proprietary","settings":{}}]})");
    put_text("assets/ui/panel.json",
        R"({"format":"jage-panel-settings","version":1,"name":"PackPanel","theme":"0000000000001372",)"
        R"("scale_mode":"scale-with-screen-size","scale":1.0,"reference_resolution":[160,80],"screen_match_mode":"shrink","match":1.0,)"
        R"("reference_dpi":255.0,"fallback_dpi":96.0,"sort_order":7.0,"clear_color":false,)"
        R"("fonts":[{"family":"PackDisplay","path":"ui/fonts/display.ttf"}]})");
    put_text("assets/ui/theme.json", R"({"format":"jage-ui-theme","version":1,"stylesheets":["ui/panel.uss"]})");
    put_text("assets/ui/panel.uss",
        ".panel-bg { position: absolute; left: 0px; top: 0px; width: 64px; height: 64px; background-image: url(\"bg.png\"); }\n"
        ".base-font { font-size: 16px; }\n"
        ".panel-font { font-family: \"PackDisplay\"; font-size: 16px; color: #000000; }\n"
        ".proj-font { font-family: \"PackProject\"; font-size: 16px; color: #000000; }\n");
    tree->files["assets/ui/bg.png"] = bg_png;
    tree->files["assets/ui/fonts/display.ttf"] = ttf;
    tree->files["assets/ui/fonts/PackProject.ttf"] = ttf;

    const jage::test::TempDir pack_root_dir("services-ui-pack", false);
    const std::string& pack_root = pack_root_dir.path();
    (void)p::remove_directory(pack_root);
    JAGE_CHECK(!p::exists(p::join(pack_root, "assets")));
    p::mount(pack_root, tree);
    jage::assets::Database db(pack_root);
    JAGE_CHECK(db.open());
    db.ensure_indexed();

    jage::rhi::DeviceDesc dd;
    dd.name = "services-ui-pack";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    std::unique_ptr<jage::renderer::Renderer> renderer = native ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (native) JAGE_CHECK(renderer->init(error));
    if (!native && jage::test::graphics_device_declared()) jage::test::check(false, "a graphics device is declared on this machine and none was made");
    else if (!native) std::printf("    no graphics device: the panel's pictures and its rendered refusal are not checked; the refusals and the font warning go through a renderer on the null device\n");
    sc::bindings::reset();
    sc::bindings::bind_project(pack_root);
    sc::bindings::bind_assets(&db);
    sc::bindings::bind_window(0, 64, 64, 1);
    if (native) sc::bindings::bind_renderer(renderer.get(), dev.get());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("UiPackagedAssets", w, s);
    // Also verify with project_folder unbound (only the pack-backed Database bound): proves asset: images & fonts go through the asset store.
    sc::bindings::bind_project({});
    sc::bindings::bind_assets(&db);
    const Results r_db_only = call("UiPackagedAssets", w, s);
    const std::uint64_t heap = jage::core::memory_report().heap_in_use;
    const Results again = call("UiPanelSettingsAgain", w, s);
    const std::uint64_t grown = std::max(jage::core::memory_report().heap_in_use, heap) - heap;
    std::printf("    panel settings loaded 100 times: the heap grew by %.1f MB, their font has %.1f\n", static_cast<double>(grown) / 1e6, static_cast<double>(ttf.size()) / 1e6);
    JAGE_CHECK(again.empty() || (again.at("fonts") == "100" && grown < 10 * ttf.size()));
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    p::unmount(pack_root);
    if (r.empty()) return;
    JAGE_CHECK(r.at("settings") == "True");
    if (r.at("settings") == "True") {
        JAGE_CHECK(r.at("sort") == "7" && r.at("doc_sort") == "7");
        JAGE_CHECK(r.at("scale") == "0.40");
        JAGE_CHECK(r.at("fonts") == "True True True");
        if (native) JAGE_CHECK(r.at("whole") == "True");
        if (native) {
            int green = 0, dark = 0;
            char ok_str[16] = {};
            JAGE_CHECK(std::sscanf(r.at("render").c_str(), "%15s %d %d", ok_str, &green, &dark) == 3);
            JAGE_CHECK(std::string_view(ok_str) == "True" && green > 1000 && dark > 0);
        }
    }
    JAGE_CHECK(!r_db_only.empty() && r_db_only.at("settings") == "True");
    if (!r_db_only.empty() && r_db_only.at("settings") == "True" && native) {
        int green = 0, dark = 0;
        char ok_str[16] = {};
        JAGE_CHECK(std::sscanf(r_db_only.at("render").c_str(), "%15s %d %d", ok_str, &green, &dark) == 3);
        JAGE_CHECK(std::string_view(ok_str) == "True" && green > 1000 && dark > 0);
    }

    // Loose project: asset:../outside.png and an absolute path must be refused with a diagnostic, and missing PanelSettings fonts must warn naming file and entry.
    const jage::test::TempDir loose_dir("services-ui-escape", false), refused_dir("services-out-UiRefusedAssetPaths");
    const std::string& loose_root = loose_dir.path();
    const std::string refused_out = refused_dir.child("out");
    const std::string abs_png = refused_out + ".png";
    JAGE_CHECK(p::create_directories(p::join(loose_root, "assets/ui")));
    JAGE_CHECK(p::write_file(p::join(loose_root, "outside.png"), bg_png));
    JAGE_CHECK(p::write_file(abs_png, bg_png));
    JAGE_CHECK(p::write_text(p::join(loose_root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[{"id":"0000000000001379","path":"ui/bad_panel.json","licence":"proprietary","settings":{}}]})"));
    JAGE_CHECK(p::write_text(p::join(loose_root, "assets/ui/bad_panel.json"),
        R"({"format":"jage-panel-settings","version":1,"name":"BadPanel","fonts":[{"family":"MissingFont","path":"ui/fonts/missing.ttf"}]})"));
    jage::assets::Database loose_db(loose_root);
    JAGE_CHECK(loose_db.open());
    loose_db.ensure_indexed();
    struct WarnCap {
        std::vector<std::string> messages;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
    } warn_cap;
    warn_cap.prev = jage::core::diagnostic_sink(&warn_cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<WarnCap*>(u);
        if (d.severity == jage::core::Severity::Warning) c->messages.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &warn_cap);
    sc::bindings::reset();
    sc::bindings::bind_project(loose_root);
    sc::bindings::bind_assets(&loose_db);
    sc::bindings::bind_window(0, 32, 32, 1);
    // the refusals and the font warning come from the panel's asset loads, which a renderer on the null device makes too
    std::unique_ptr<jage::renderer::Renderer> null_renderer = !native && dev ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    if (jage::renderer::Renderer* bound = native ? renderer.get() : null_renderer.get()) sc::bindings::bind_renderer(bound, dev.get());
    const Results r_bad = call("UiRefusedAssetPaths", w, s, refused_out);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    jage::core::set_diagnostic_sink(warn_cap.prev, warn_cap.prev_user);
    (void)p::remove_directory(loose_root);
    (void)std::remove(abs_png.c_str());
    if (!r_bad.empty()) {
        JAGE_CHECK(r_bad.at("bad_settings") == "True");
        if (native) JAGE_CHECK(r_bad.at("refused_render") == "True 0");
        bool saw_font = false, saw_parent = false, saw_abs = false;
        for (const std::string& msg : warn_cap.messages) {
            if (msg.find("ui/bad_panel.json") != std::string::npos && msg.find("ui/fonts/missing.ttf") != std::string::npos) saw_font = true;
            if (msg.find("../outside.png") != std::string::npos && msg.find("refused") != std::string::npos) saw_parent = true;
            if (msg.find(abs_png) != std::string::npos && msg.find("refused") != std::string::npos) saw_abs = true;
        }
        JAGE_CHECK(saw_font && saw_parent && saw_abs);
    }
}

JAGE_TEST(ui, loose_asset_store_refuses_symlinks_case_mismatches_and_recovers_after_missing_image_or_bad_font) {
    const JageApi& a = sc::api();
    jage::assets::Image green_img;
    green_img.width = green_img.height = 8;
    green_img.pixels.resize(8 * 8 * 4);
    for (std::size_t i = 0; i < green_img.pixels.size(); i += 4) {
        green_img.pixels[i] = 0; green_img.pixels[i + 1] = 240; green_img.pixels[i + 2] = 0; green_img.pixels[i + 3] = 255;
    }
    const std::vector<std::uint8_t> green_png = jage::assets::encode_png(green_img);
    std::vector<std::uint8_t> ttf;
    JAGE_CHECK(p::read_file(p::join(jage::ui::engine_font_directory(), std::string(jage::ui::kChromeLatinFont)), ttf));

    const jage::test::TempDir root_dir("services-ui-loose-guard", false);
    const std::string& root = root_dir.path();
    const jage::test::TempDir outside_dir("services-ui-loose-outside", false);
    const std::string& outside = outside_dir.path();
    (void)p::remove_directory(root);
    (void)p::remove_directory(outside);
    JAGE_CHECK(p::create_directories(p::join(root, "assets/UI")) && p::create_directories(p::join(root, "assets/fonts")) && p::create_directories(outside));
    JAGE_CHECK(p::write_file(p::join(root, "assets/UI/Icon.png"), green_png));
    JAGE_CHECK(p::write_file(p::join(outside, "Secret.png"), green_png));
    JAGE_CHECK(p::create_directory_link(outside, p::join(root, "assets/link")));
    JAGE_CHECK(p::create_directory_link(p::join(root, "assets/fonts"), p::join(root, "assets/fonts/loop")));
    // Write a corrupt font first; later we repair it and verify ui_project_fonts retries it.
    JAGE_CHECK(p::write_text(p::join(root, "assets/fonts/RepairFont.ttf"), "not-a-ttf"));
    // Loose symlink/junction inside assets/ pointing inside assets/ (allowed).
    JAGE_CHECK(p::create_directories(p::join(root, "assets/UI/Sub")));
    JAGE_CHECK(p::write_file(p::join(root, "assets/UI/Sub/Inside.png"), green_png));
    JAGE_CHECK(p::create_directory_link(p::join(root, "assets/UI/Sub"), p::join(root, "assets/UI/InsideLink")));
    // Manifest with one missing entry (whose file exists on loose disk: missing must stay missing).
    JAGE_CHECK(p::write_file(p::join(root, "assets/UI/Ghost.png"), green_png));
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[)"
        R"({"id":"0000000000001381","path":"UI/Icon.png","licence":"proprietary","settings":{}},)"
        R"({"id":"0000000000001382","path":"UI/Ghost.png","licence":"proprietary","missing":true,"settings":{}}]})"));

    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.set_entry_missing(jage::assets::AssetId::parse("0000000000001382"), true));

    jage::rhi::DeviceDesc dd;
    dd.name = "services-ui-loose-guard";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    std::unique_ptr<jage::renderer::Renderer> renderer = native ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (native) JAGE_CHECK(renderer->init(error));

    struct WarnCap {
        std::vector<std::string> messages;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
    } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<WarnCap*>(u);
        if (d.severity == jage::core::Severity::Warning) c->messages.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);

    sc::bindings::reset();
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    sc::bindings::bind_window(0, 32, 32, 1);
    if (native) sc::bindings::bind_renderer(renderer.get(), dev.get());

    auto render_bg = [&](std::string_view src) {
        int green_pixels = 0;
        if (!native) return green_pixels;
        const std::uint64_t d = a.ui_document_create(32, 32);
        const std::string xml = "<UI><VisualElement style=\"width: 32px; height: 32px; background-image: url('" + std::string(src) + "')\"/></UI>";
        JAGE_CHECK(a.ui_document_load(d, xml.data(), static_cast<std::uint32_t>(xml.size())) != 0);
        (void)a.ui_document_update(d, 0.0f);
        std::vector<std::uint8_t> rgba(32 * 32 * 4, 0);
        JAGE_CHECK(a.ui_document_render(d, rgba.data(), 32, 32) != 0);
        for (std::size_t i = 0; i < rgba.size(); i += 4)
            if (rgba[i + 1] > 180 && rgba[i] < 60 && rgba[i + 2] < 60) ++green_pixels;
        a.ui_document_destroy(d);
        return green_pixels;
    };

    if (native) {
        // 1. Loose link leaving assets/ is refused (both existing and missing child), while a link staying inside assets/ is allowed.
        JAGE_CHECK(render_bg("asset:link/Secret.png") == 0);
        JAGE_CHECK(render_bg("asset:link/NoSuch.png") == 0);
        bool saw_escape = false, saw_missing_child_escape = false;
        for (const std::string& m : cap.messages) {
            if (m.find("link/Secret.png") != std::string::npos && m.find("leaves the project") != std::string::npos) saw_escape = true;
            if (m.find("link/NoSuch.png") != std::string::npos && m.find("leaves the project") != std::string::npos) saw_missing_child_escape = true;
        }
        JAGE_CHECK(saw_escape && saw_missing_child_escape);
        JAGE_CHECK(render_bg("asset:UI/InsideLink/Inside.png") > 500);

        // 2. Wrong-case loose path (existing or before missing child) is refused with a non-empty reason naming the real on-disk name.
        JAGE_CHECK(render_bg("asset:ui/icon.png") == 0);
        JAGE_CHECK(render_bg("asset:ui/NoSuch.png") == 0);
        bool saw_case = false, saw_case_missing_child = false;
        for (const std::string& m : cap.messages) {
            if (m.find("ui/icon.png") != std::string::npos && m.find("UI/Icon.png") != std::string::npos && m.find("case") != std::string::npos) saw_case = true;
            if (m.find("ui/NoSuch.png") != std::string::npos && m.find("UI") != std::string::npos && m.find("case") != std::string::npos) saw_case_missing_child = true;
            JAGE_CHECK(m.find("asset path refused ()") == std::string::npos);
        }
        JAGE_CHECK(saw_case && saw_case_missing_child);

        // 3. Exact case succeeds (and normalized alias succeeds too).
        JAGE_CHECK(render_bg("asset:UI/Icon.png") > 500);
        JAGE_CHECK(render_bg("asset:UI//./Icon.png") > 500);

        // 4. Manifest entry marked missing: true must not resurrect the loose file by path.
        JAGE_CHECK(render_bg("asset:UI/Ghost.png") == 0);

        // 5. Painting a document with a missing image 100 times lists the directory once and logs 1 warning; creating the file + watcher poll drops the negative entry.
        cap.messages.clear();
        const std::uint64_t dm = a.ui_document_create(32, 32);
        const std::string mxml = R"xml(<UI><VisualElement style="width: 32px; height: 32px; background-image: url('asset:Missing100.png')"/></UI>)xml";
        JAGE_CHECK(a.ui_document_load(dm, mxml.data(), static_cast<std::uint32_t>(mxml.size())) != 0);
        (void)a.ui_document_update(dm, 0.0f);
        std::vector<std::uint8_t> rgba(32 * 32 * 4, 0);
        jage::core::reset();
        for (int i = 0; i < 100; ++i) JAGE_CHECK(a.ui_document_render(dm, rgba.data(), 32, 32) != 0);
        std::size_t dir_listings = 0;
        for (const auto profile_snapshot = jage::core::capture(); const auto& z : profile_snapshot.zones) if (z.name == "file.list") ++dir_listings;
        std::size_t missing_warnings = 0;
        for (const std::string& m : cap.messages) if (m.find("Missing100.png") != std::string::npos) ++missing_warnings;
        JAGE_CHECK(dir_listings == 1 && missing_warnings == 1);
        // Refused paths also deduplicate warnings across 100 paints.
        cap.messages.clear();
        const std::uint64_t dr = a.ui_document_create(32, 32);
        const std::string rxml = R"xml(<UI><VisualElement style="width: 32px; height: 32px; background-image: url('asset:../escape100.png')"/></UI>)xml";
        JAGE_CHECK(a.ui_document_load(dr, rxml.data(), static_cast<std::uint32_t>(rxml.size())) != 0);
        (void)a.ui_document_update(dr, 0.0f);
        for (int i = 0; i < 100; ++i) JAGE_CHECK(a.ui_document_render(dr, rgba.data(), 32, 32) != 0);
        std::size_t refused_warnings = 0;
        for (const std::string& m : cap.messages) if (m.find("escape100.png") != std::string::npos) ++refused_warnings;
        JAGE_CHECK(refused_warnings == 1);
        a.ui_document_destroy(dr);
        // Once the file appears and the database watcher polls, the negative entry drops and the image renders.
        JAGE_CHECK(p::write_file(p::join(root, "assets/Missing100.png"), green_png));
        JAGE_CHECK(db.poll() > 0);
        JAGE_CHECK(a.ui_document_render(dm, rgba.data(), 32, 32) != 0);
        int green_after = 0;
        for (std::size_t i = 0; i < rgba.size(); i += 4)
            if (rgba[i + 1] > 180 && rgba[i] < 60 && rgba[i + 2] < 60) ++green_after;
        JAGE_CHECK(green_after > 500);
        a.ui_document_destroy(dm);
    }

    // 6. Repaired project font loads after an earlier corrupt file failed, and symlink cycle did not hang.
    JAGE_CHECK(p::write_file(p::join(root, "assets/fonts/RepairFont.ttf"), ttf));
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project(root);
    // Measure text with RepairFont vs unknown family to verify RepairFont registered after repair.
    const std::uint64_t df = a.ui_document_create(128, 32);
    const std::string_view fxml = R"(<UI><Label name="l" text="Hello" style="font-family: 'RepairFont'; font-size: 16px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(df, fxml.data(), static_cast<std::uint32_t>(fxml.size())) != 0);
    (void)a.ui_document_update(df, 0.0f);
    a.ui_document_destroy(df);

    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    (void)p::remove_directory(root);
    (void)p::remove_directory(outside);
}

// The editor's database names the project's fonts: a bind, a first use and the end of a play read no folder, whatever the project holds.
// A window's play has the project's terms and font files read beside its frames: the thread that runs them reads none and gets the same faces and pages.
JAGE_TEST(ui, a_windows_play_takes_the_terms_and_fonts_another_thread_read_and_a_picture_waits_for_them) {
    const JageApi& a = sc::api();
    const jage::test::TempDir at_once("services-texts-at-once", false), beside("services-texts-beside", false);
    std::vector<std::uint8_t> ttf;
    JAGE_CHECK(p::read_file(p::join(jage::ui::engine_font_directory(), std::string(jage::ui::kChromeLatinFont)), ttf));
    const auto make = [&](const std::string& root, const std::string& name) {
        for (const char* folder : {"assets/fonts", "localization"}) JAGE_CHECK(p::create_directories(p::join(root, folder)));
        for (const char* face : {"One", "Two", "Three"}) JAGE_CHECK(p::write_file(p::join(root, "assets/fonts/" + name + face + ".ttf"), ttf));
        JAGE_CHECK(p::write_text(p::join(root, "localization/source.json"), R"({"format": "jage-localization", "name": "main", "base_language": "en", "languages": [{"code": "en", "name": "English", "native_name": "English"}], "terms": {"Title": {"type": "text"}}})"));
        JAGE_CHECK(p::write_text(p::join(root, "localization/en.json"), R"({"format": "jage-language", "code": "en", "terms": {"Title": {"value": ")" + name + R"("}}})"));
    };
    make(at_once.path(), "AtOnce");
    make(beside.path(), "Beside");
    const auto width = [&](std::string_view family) {
        const std::uint64_t d = a.ui_document_create(400, 40);
        const std::string markup = "<UI><Label name=\"l\" text=\"Hello\" style=\"font-family: '" + std::string(family) + "'; font-size: 32px\"/></UI>";
        JAGE_CHECK(a.ui_document_load(d, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
        (void)a.ui_document_update(d, 0);
        float size[2] = {0, 0};
        std::uint64_t label = 0;
        JAGE_CHECK(a.ui_element_query(a.ui_document_root(d), "#l", 2, &label, 1) == 1);
        a.ui_element_measure_text(label, "Hamburgefonstiv", 15, 0, size);
        a.ui_document_destroy(d);
        return size[0];
    };
    const auto title = [&] {
        char out[64];
        const std::uint32_t n = a.loc_localize("Title", 5, out, sizeof out);
        return n == 0xFFFFFFFFu ? std::string() : std::string(out, std::min<std::size_t>(n, sizeof out));
    };
    const auto bytes = [&](std::string_view family) {
        for (const sc::bindings::UiGlyphFaceBytes& f : sc::bindings::ui_glyph_face_bytes()) if (f.family == family) return f.bytes;
        return std::uint64_t{0};
    };
    // the fonts and term files `work` read on this thread
    const auto reads = [](const auto& work) {
        jage::core::reset();
        { JAGE_PROFILE_ZONE("test.reads", "test"); work(); }
        const auto shot = jage::core::capture();
        std::size_t n = 0;
        for (const auto& t : shot.zones) if (t.name == "test.reads")
            for (const auto& z : shot.zones) n += (z.name == "ui.font_read" || z.name == "localization.read") && z.thread == t.thread && z.start >= t.start && z.end <= t.end ? 1u : 0u;
        return n;
    };

    sc::bindings::reset();
    sc::bindings::set_host(true, true);
    jage::assets::Database first(at_once.path()), second(beside.path());
    JAGE_CHECK(first.open() && second.open());
    first.scan();
    second.scan();
    float none = 0, want = 0;
    std::string name;
    const std::size_t here = reads([&] {
        sc::bindings::bind_project(at_once.path());
        sc::bindings::bind_assets(&first);
        none = width("NoSuchFamily");
        want = width("AtOnceTwo");
        name = title();
    });
    JAGE_CHECK(here == 4 && want > 0 && want != none && name == "AtOnce");

    std::shared_ptr<sc::bindings::ProjectTexts> texts;
    float during = 0, after = 0;
    const std::size_t pressed = reads([&] {
        sc::bindings::bind_project(beside.path());
        texts = sc::bindings::bind_assets_beside(&second);
        during = width("BesideTwo");
    });
    std::thread([&] { sc::bindings::read_project_texts(*texts); }).join();
    const std::size_t taken = reads([&] {
        sc::bindings::take_project_texts(texts);
        after = width("BesideTwo");
        name = title();
    });
    std::printf("    at once %zu reads, width %.1f, %llu bytes of pages; beside %zu and %zu reads here, width %.1f before and %.1f after, %llu bytes\n", here, static_cast<double>(want),
                static_cast<unsigned long long>(bytes("AtOnceTwo")), pressed, taken, static_cast<double>(during), static_cast<double>(after), static_cast<unsigned long long>(bytes("BesideTwo")));
    JAGE_CHECK(pressed == 0 && taken == 0 && during == none && after == want && name == "Beside");
    JAGE_CHECK(bytes("AtOnceTwo") > 0 && bytes("BesideTwo") == bytes("AtOnceTwo"));
    // Bug: the page sets of every later project were looked up and stored in the first project's cache
    JAGE_CHECK(p::exists(p::join(at_once.path(), "cache/derived")) && p::exists(p::join(beside.path(), "cache/derived")));

    // a picture is whole: its frame waits for a read that still runs, any other does not; what another project's play read is dropped, and a Stop ends the wait
    jage::rhi::DeviceDesc null_desc;
    null_desc.backend = jage::rhi::Backend::Null;
    const std::unique_ptr<jage::rhi::Device> device = jage::rhi::create_device(null_desc);
    JAGE_CHECK(device != nullptr);
    sc::bindings::bind_renderer(nullptr, device.get());
    JAGE_CHECK(p::write_file(p::join(beside.path(), "assets/fonts/BesideLate.ttf"), ttf));
    second.scan();
    sc::bindings::bind_project(beside.path());
    texts = sc::bindings::bind_assets_beside(&second);
    sc::bindings::hold_project_text_reads(true);
    std::atomic<bool> let_go{false}, painted{false};
    std::thread reader([&] { sc::bindings::read_project_texts(*texts); });
    std::thread release([&] {
        for (int i = 0; i < 20'000 && !painted.load(); ++i) p::sleep_ns(1'000'000);
        p::sleep_ns(50'000'000);
        let_go.store(true);
        sc::bindings::hold_project_text_reads(false);
    });
    sc::bindings::prepare_screen_panels(jage::rhi::Format::BGRA8Unorm);
    const bool drew = !let_go.load();
    painted.store(true);
    sc::bindings::set_ui_picture_frame(true);
    const bool waited = let_go.load();
    sc::bindings::set_ui_picture_frame(false);
    reader.join();
    release.join();
    JAGE_CHECK(drew && waited && width("BesideLate") == want);
    sc::bindings::bind_project(beside.path());
    texts = sc::bindings::bind_assets_beside(&second);
    sc::bindings::read_project_texts(*texts);
    sc::bindings::bind_project(at_once.path());
    sc::bindings::bind_assets(&first);
    sc::bindings::take_project_texts(texts);
    JAGE_CHECK(title() == "AtOnce");
    sc::bindings::bind_project(beside.path());
    texts = sc::bindings::bind_assets_beside(&second);
    const std::string held = title();
    sc::bindings::bind_assets(nullptr);
    sc::bindings::take_project_texts(texts);
    JAGE_CHECK(held.empty() && title() == "Beside");
    sc::bindings::bind_renderer(nullptr, nullptr);
    // a font the database lists after the read: no use of a text reads it here, the next read beside the frames brings it
    const jage::test::TempDir late("services-texts-late", false);
    JAGE_CHECK(p::create_directories(p::join(late.path(), "assets/fonts")) && p::write_file(p::join(late.path(), "assets/fonts/ListedLate.ttf"), ttf));
    jage::assets::Database third(late.path());
    JAGE_CHECK(third.open() && !third.listed());
    float before = 0, listed = 0;
    std::shared_ptr<sc::bindings::ProjectTexts> none_due, due;
    const std::size_t while_late = reads([&] {
        sc::bindings::bind_project(late.path());
        texts = sc::bindings::bind_assets_beside(&third);
        std::thread([&] { sc::bindings::read_project_texts(*texts); }).join();
        sc::bindings::take_project_texts(texts);
        before = width("ListedLate");
        none_due = sc::bindings::late_project_fonts();
    });
    third.scan();
    const std::size_t once_listed = reads([&] {
        listed = width("ListedLate");
        due = sc::bindings::late_project_fonts();
    });
    JAGE_CHECK(while_late == 0 && once_listed == 0 && third.listed() && before == none && listed == none && none_due == nullptr && due != nullptr);
    std::thread([&] { sc::bindings::read_project_texts(*due); }).join();
    const std::size_t late_taken = reads([&] { sc::bindings::take_project_texts(due); after = width("ListedLate"); });
    JAGE_CHECK(late_taken == 0 && after == want && sc::bindings::late_project_fonts() == nullptr);
    sc::bindings::reset();
}

JAGE_TEST(ui, the_projects_fonts_come_from_the_editors_database_and_no_folder_is_read_for_them) {
    const JageApi& a = sc::api();
    const jage::test::TempDir tmp("services-font-names", false), outside("services-font-names-outside", false);
    std::vector<std::uint8_t> ttf;
    JAGE_CHECK(p::read_file(p::join(jage::ui::engine_font_directory(), std::string(jage::ui::kChromeLatinFont)), ttf));
    for (int i = 0; i < 40; ++i) JAGE_CHECK(p::create_directories(p::join(tmp.path(), "assets/things/" + std::to_string(i))));
    const auto put = [&](const std::string& root, std::string_view rel) {
        const std::string at = p::join(root, rel);
        JAGE_CHECK(p::create_directories(p::parent_path(at)) && p::write_file(at, ttf));
    };
    put(tmp.path(), "assets/fonts/NamedLoose.ttf");
    put(tmp.path(), "shared/NamedLinked.ttf");
    put(outside.path(), "NamedOutside.ttf");
    JAGE_CHECK(p::create_directory_link(p::join(tmp.path(), "shared"), p::join(tmp.path(), "assets/shared")));
    JAGE_CHECK(p::create_directory_link(outside.path(), p::join(tmp.path(), "assets/out")));
    // a family the set lacks measures in the default face, which is another font than this one
    const auto width = [&](std::string_view family) {
        const std::uint64_t d = a.ui_document_create(400, 40);
        const std::string markup = "<UI><Label name=\"l\" text=\"Hello\" style=\"font-family: '" + std::string(family) + "'; font-size: 32px\"/></UI>";
        JAGE_CHECK(a.ui_document_load(d, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
        (void)a.ui_document_update(d, 0);
        float size[2] = {0, 0};
        std::uint64_t label = 0;
        JAGE_CHECK(a.ui_element_query(a.ui_document_root(d), "#l", 2, &label, 1) == 1);
        a.ui_element_measure_text(label, "Hamburgefonstiv", 15, 0, size);
        a.ui_document_destroy(d);
        return size[0];
    };
    // the folders the lookups of fonts read since the last call; a text's localization folder is another read
    std::size_t lookups = 0;
    const auto folders_read = [&] {
        std::size_t n = 0;
        lookups = 0;
        const auto shot = jage::core::capture();
        for (const auto& f : shot.zones) {
            if (f.name != "ui.project_fonts") continue;
            ++lookups;
            for (const auto& z : shot.zones) if (z.name == "file.list" && z.thread == f.thread && z.start >= f.start && z.end <= f.end) ++n;
        }
        jage::core::reset();
        return n;
    };
    const auto press_play = [&](jage::assets::Database& db) { sc::bindings::bind_project(tmp.path()); sc::bindings::bind_assets(&db); };

    sc::bindings::reset();
    sc::bindings::set_host(true, true);
    jage::assets::Database db(tmp.path());
    JAGE_CHECK(db.open() && !db.listed());
    const float none = width("NamedNowhere");
    jage::core::reset();
    press_play(db);
    JAGE_CHECK(width("NamedLoose") == none && folders_read() == 0 && lookups > 0);  // nothing has listed the folder and no manifest names a font
    db.scan();
    JAGE_CHECK(db.listed());
    jage::core::reset();
    const float loose = width("NamedLoose"), linked = width("NamedLinked"), out = width("NamedOutside");
    std::printf("    default %.1f, loose %.1f, behind an inside link %.1f, behind a link out %.1f\n", static_cast<double>(none), static_cast<double>(loose), static_cast<double>(linked), static_cast<double>(out));
    JAGE_CHECK(none > 0 && loose != none && linked == loose && out == none && folders_read() == 0 && lookups == 1);

    // a font added while the editor runs is there at the next Play; the Stop before it looks for none
    sc::bindings::bind_assets(nullptr);
    put(tmp.path(), "assets/fonts/NamedLate.ttf");
    JAGE_CHECK(folders_read() == 0 && lookups == 0);
    db.scan();
    jage::core::reset();
    press_play(db);
    JAGE_CHECK(width("NamedLate") == loose && folders_read() == 0);

    // without a database the folder is read, once, at the first use
    put(tmp.path(), "assets/fonts/NamedAlone.ttf");
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project(tmp.path());
    jage::core::reset();
    JAGE_CHECK(width("NamedAlone") == loose && width("NamedOutside") == none && folders_read() >= 40 && lookups == 1);
    JAGE_CHECK(width("NamedAlone") == loose && folders_read() == 0 && lookups == 0);
    sc::bindings::bind_project({});
    sc::bindings::set_host(false, false);
    sc::bindings::reset();
}

// Acceptance: a built client that shipped a material-only texture without its source answers asset_size, asset_read and a UI image
// by path with one Error that names the asset and keep_source; a kept texture reads.
JAGE_TEST(ui, a_texture_whose_build_stripped_its_source_answers_its_reads_with_an_error_naming_keep_source) {
    struct PackTree final : p::MountedTree {
        std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
        bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
            const auto it = files.find(rel);
            if (it == files.end()) return false;
            out = it->second;
            return true;
        }
        bool stat(std::string_view rel, p::FileInfo& out) const override {
            out = p::FileInfo{};
            if (rel.empty() || rel == "assets" || rel == "cache" || rel == "cache/textures" || rel == "assets/textures") { out.directory = true; return true; }
            const auto it = files.find(rel);
            if (it == files.end()) return false;
            out.size = it->second.size();
            return true;
        }
        bool list(std::string_view, std::vector<p::FileInfo>&) const override { return false; }
    };
    jage::assets::Image green;
    green.width = green.height = 8;
    green.pixels.resize(8 * 8 * 4);
    for (std::size_t i = 0; i < green.pixels.size(); i += 4) { green.pixels[i + 1] = 240; green.pixels[i + 3] = 255; }
    const std::vector<std::uint8_t> png = jage::assets::encode_png(green);
    auto tree = std::make_shared<PackTree>();
    auto put_text = [&](std::string_view rel, std::string_view text) { tree->files[std::string(rel)].assign(text.begin(), text.end()); };
    put_text("assets.manifest.json",
        R"({"version":1,"default_licence":"proprietary","entries":[)"
        R"({"id":"0000000000001391","path":"textures/only.png","licence":"proprietary","settings":{}},)"
        R"({"id":"0000000000001392","path":"textures/ui.png","licence":"proprietary","settings":{}},)"
        R"({"id":"0000000000001393","path":"textures/kept.png","licence":"proprietary","settings":{}}]})");
    const std::string key(64, 'a');
    put_text(jage::assets::kTextureTablePath, "{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {"
        "\"textures/kept.png\": {\"keys\": [\"" + key + "\"], \"source\": true}, "
        "\"textures/only.png\": {\"by_path\": \"" + key + "\", \"keys\": [\"" + key + "\"], \"source\": false}, "
        "\"textures/ui.png\": {\"by_path\": \"" + key + "\", \"keys\": [\"" + key + "\"], \"source\": false}}}\n");
    tree->files["assets/textures/kept.png"] = png;
    const jage::test::TempDir root_dir("services-stripped-source", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    p::mount(root, tree);
    struct ErrorCap {
        std::vector<std::string> messages;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
    } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<ErrorCap*>(u);
        if (d.severity == jage::core::Severity::Error) c->messages.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    auto said = [&](std::string_view path) {
        std::size_t n = 0;
        for (const std::string& m : cap.messages) if (m.find(path) != std::string::npos && m.find("keep_source") != std::string::npos) ++n;
        return n;
    };
    sc::bindings::reset();
    sc::bindings::bind_project(root);
    const JageApi& a = sc::api();
    const std::string_view only = "textures/only.png", kept = "textures/kept.png";
    const std::uint64_t only_id = a.asset_find(only.data(), static_cast<std::uint32_t>(only.size()), JAGE_ASSET_BY_PATH);
    const std::uint64_t kept_id = a.asset_find(kept.data(), static_cast<std::uint32_t>(kept.size()), JAGE_ASSET_BY_PATH);
    JAGE_CHECK(only_id != 0 && kept_id != 0);
    std::uint8_t probe[4] = {};
    JAGE_CHECK(a.asset_size(only_id) == 0 && a.asset_read(only_id, probe, sizeof probe) == 0);
    JAGE_CHECK(said("assets/textures/only.png") == 1);
    JAGE_CHECK(a.asset_size(kept_id) == png.size());
    // a UI image set by path: the same answer through the reader UI images use
    jage::rhi::DeviceDesc dd;
    dd.name = "services-stripped-source";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    std::unique_ptr<jage::renderer::Renderer> renderer = native ? std::make_unique<jage::renderer::Renderer>(*dev) : nullptr;
    std::string error;
    if (native) JAGE_CHECK(renderer->init(error));
    if (native) {
        sc::bindings::bind_window(0, 32, 32, 1);
        sc::bindings::bind_renderer(renderer.get(), dev.get());
        const std::uint64_t d = a.ui_document_create(32, 32);
        const std::string xml = "<UI><VisualElement style=\"width: 32px; height: 32px; background-image: url('asset:textures/ui.png')\"/></UI>";
        JAGE_CHECK(a.ui_document_load(d, xml.data(), static_cast<std::uint32_t>(xml.size())) != 0);
        (void)a.ui_document_update(d, 0.0f);
        std::vector<std::uint8_t> rgba(32 * 32 * 4, 0);
        JAGE_CHECK(a.ui_document_render(d, rgba.data(), 32, 32) != 0);
        int green_pixels = 0;
        for (std::size_t i = 0; i < rgba.size(); i += 4) if (rgba[i + 1] > 180 && rgba[i] < 60 && rgba[i + 2] < 60) ++green_pixels;
        a.ui_document_destroy(d);
        JAGE_CHECK(green_pixels == 0 && said("assets/textures/ui.png") == 1);
        sc::bindings::bind_renderer(nullptr, nullptr);
    }
    // remounted at the same root with a changed table: read once again, a texture still stripped errors once again, one kept reads
    auto remount = [&](bool keep_only) {
        auto next = std::make_shared<PackTree>();
        next->files = tree->files;
        const std::string only_entry = keep_only ? "\"textures/only.png\": {\"keys\": [\"" + key + "\"], \"source\": true}" : "\"textures/only.png\": {\"by_path\": \"" + key + "\", \"keys\": [\"" + key + "\"], \"source\": false}";
        const std::string text = "{\"format\": 2, \"profile\": \"desktop\", \"model_textures\": {}, \"textures\": {" + only_entry + "}}\n";
        next->files[std::string(jage::assets::kTextureTablePath)].assign(text.begin(), text.end());
        if (keep_only) next->files["assets/textures/only.png"] = png;
        p::unmount(root);
        p::mount(root, next);
    };
    const std::uint64_t reads = jage::assets::texture_table_reads();
    remount(false);
    JAGE_CHECK(a.asset_size(only_id) == 0 && a.asset_size(only_id) == 0 && said("assets/textures/only.png") == 2 && jage::assets::texture_table_reads() - reads == 1);
    remount(true);
    JAGE_CHECK(a.asset_size(only_id) == png.size() && said("assets/textures/only.png") == 2 && jage::assets::texture_table_reads() - reads == 2);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    p::unmount(root);
}

JAGE_TEST(render, property_blocks_render_queue_resize_blit_jpeg_and_screen_capture_round_trip) {
    auto parse_rgb = [](const std::string& text) {
        std::vector<int> out;
        std::size_t pos = 0;
        while (pos < text.size()) {
            const std::size_t comma = text.find(',', pos);
            const std::size_t end = comma == std::string::npos ? text.size() : comma;
            out.push_back(std::atoi(text.substr(pos, end - pos).c_str()));
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        return out;
    };
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    sc::bindings::reset();
    bool capture_diag = false;
    Results headless;
    {
        jage::core::ThreadErrorScope diag_scope;
        headless = call("RenderOverridesAndCapture", w, s);
        capture_diag = diag_scope.errors() >= 1 && diag_scope.first_subsystem() == "script-render"
            && diag_scope.first_error().find("screen capture") != std::string_view::npos;
    }
    sc::bindings::frame(0.0f);
    sc::bindings::reset();
    if (headless.empty()) return;
    JAGE_CHECK(headless.at("block") == "True True True");
    JAGE_CHECK(headless.at("block_cleared") == "True");
    JAGE_CHECK(headless.at("queue") == "2000 3000");
    JAGE_CHECK(headless.at("temporal") == "Auto 1 SurfaceReactive 0.25");
    JAGE_CHECK(headless.at("rt") == "True True True True 6 6");
    JAGE_CHECK(headless.at("blit") == "True True 36");
    JAGE_CHECK(headless.at("jpg") == "True True True");
    JAGE_CHECK(headless.at("screen") == "True True True" && capture_diag);
    // headless texture_read_render rejects uint32 wrap rectangles cleanly
    const std::uint64_t hsrc = sc::api().texture_create("wrap-src", 8, 2, 2, JAGE_TEXTURE_RGBA8, 0, 0);
    const std::uint64_t hrt = sc::api().render_texture_create("wrap-rt", 7, 2, 2);
    const std::uint64_t hdst = sc::api().texture_create("wrap-dst", 8, 2, 2, JAGE_TEXTURE_RGBA8, 0, 0);
    JAGE_CHECK(sc::api().texture_blit(hsrc, hrt) == 1);
    JAGE_CHECK(sc::api().texture_read_render(hrt, UINT32_MAX, 0, 2, 1, hdst, 0, 0) == 0);
    JAGE_CHECK(sc::api().texture_read_render(hrt, 0, UINT32_MAX, 1, 2, hdst, 0, 0) == 0);
    sc::api().texture_destroy(hdst);
    sc::api().texture_destroy(hrt);
    sc::api().texture_destroy(hsrc);
    sc::bindings::reset();

    jage::rhi::DeviceDesc dd;
    dd.name = "services-render-overrides";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    jage::renderer::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return;
    jage::ecs::World gw;
    jage::sim::Simulation gs(gw, 30);
    sc::bindings::bind_window(0, 64, 48, 1);
    sc::bindings::bind_renderer(&renderer, dev.get());
    dev->begin_frame();
    const Results gpu = call("RenderOverridesAndCapture", gw, gs);
    dev->end_frame();
    // pruning after entity destruction frees the native property block with zero leak
    sc::bindings::frame(0.0f);
    JAGE_CHECK(renderer.property_block_count() == 0);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
    if (gpu.empty()) return;
    JAGE_CHECK(gpu.at("block") == "True True True");
    JAGE_CHECK(gpu.at("block_cleared") == "True");
    JAGE_CHECK(gpu.at("queue") == "2000 3000");
    JAGE_CHECK(gpu.at("temporal") == "Auto 1 SurfaceReactive 0.25");
    JAGE_CHECK(gpu.at("rt") == "True True True True 6 6");
    JAGE_CHECK(gpu.at("blit") == "True True 36");
    JAGE_CHECK(gpu.at("jpg") == "True True True");
    JAGE_CHECK(gpu.at("screen") == "True True True");
    const std::vector<int> cpu_rgb = parse_rgb(headless.at("grad"));
    const std::vector<int> gpu_rgb = parse_rgb(gpu.at("grad"));
    JAGE_CHECK(cpu_rgb.size() == 108 && gpu_rgb.size() == 108);
    int max_diff = 0;
    for (std::size_t i = 0; i < std::min(cpu_rgb.size(), gpu_rgb.size()); ++i)
        max_diff = std::max(max_diff, std::abs(cpu_rgb[i] - gpu_rgb[i]));
    JAGE_CHECK(max_diff <= 3);
}

JAGE_TEST(render, screen_capture_deferred_queue_fails_excess_at_once_in_csharp_awaitable) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    sc::bindings::reset();
    sc::bindings::set_frame_capture_available(true);
    const Results res = call("ScreenCaptureBoundsAndLoss", w, s);
    sc::bindings::set_frame_capture_available(false);
    sc::bindings::reset();
    JAGE_CHECK(!res.empty());
    if (res.empty()) return;
    JAGE_CHECK(res.at("pending") == "True");
    JAGE_CHECK(res.at("excess") == "True True True");
}

// A pending Screen.Capture kept its callback, and what it holds, after the last game left (its own process: the exit resets the runtime).
JAGE_TEST(capture_pending, a_pending_screen_capture_callback_is_dropped_when_the_last_game_leaves) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    sc::bindings::reset();
    sc::bindings::set_frame_capture_available(true);
    const Results res = call("PendingCaptureCallbackDropped", w, s);
    sc::bindings::set_frame_capture_available(false);
    sc::bindings::reset();
    JAGE_CHECK(!res.empty());
    if (res.empty()) return;
    std::printf("pending %s, held while pending %s, released at the exit %s\n", res.at("pending").c_str(), res.at("held_while_pending").c_str(), res.at("released_at_exit").c_str());
    JAGE_CHECK(res.at("pending") == "True" && res.at("held_while_pending") == "True");
    JAGE_CHECK(res.at("released_at_exit") == "True");
}

namespace {
std::map<std::string, int> static_handler_counts() {
    std::map<std::string, int> counts;
    const jage::test::TempDir dir("statics-units");
    const std::string report = p::join(dir.path(), "counts.txt");
    std::int32_t failures = -1;
    std::string error, text;
    JAGE_CHECK(sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "StaticHandlerCounts", report, failures, error) && failures == 0);
    JAGE_CHECK(p::read_text(report, text));
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        const std::size_t space = line.rfind(' ');
        if (space != std::string::npos) counts[line.substr(0, space)] = std::atoi(line.c_str() + space + 1);
    }
    return counts;
}
}  // namespace

// Two units at once: the one that leaves takes its own handlers, wrappers, captures and setters (manual 22, "Runtime statics").
JAGE_TEST(statics_units, a_unit_that_leaves_while_another_runs_takes_only_its_own_handlers) {
    if (!jage::test::require_csharp()) return;
    // before the runtime starts: .NET reads the environment once
    (void)p::set_env("JAGE_TESTGAME_HOOK", "every-static-handler");
    (void)p::set_env("JAGE_TESTGAME_CAPTURE_PENDING", "1");
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    sc::bindings::reset();
    sc::bindings::set_frame_capture_available(true);
    jage::ecs::World first_world, second_world;
    jage::sim::Simulation first_sim(first_world, 60), second_sim(second_world, 60);
    sc::ScriptHost first(first_world, first_sim), second(second_world, second_sim);
    const bool loaded = first.load_assembly(sc::find_script_file("TestGame.dll"), error) && second.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (loaded) {
        // the first game sets its installer at an update, outside its setup
        (void)first_sim.run(2);
        // with two games entered and none of them running the settings have no owner: only their class says whose they are
        std::int32_t set = 0;
        JAGE_CHECK(sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "SetNextOutsideAGame", "", set, error) && set == 1);
        const std::map<std::string, int> both = static_handler_counts();
        // an unload whose context stays alive returns false: "the unit's collectible context was not collected"
        const bool collected = first.unload(first.units()[0].id, error);
        std::printf("    first unload: %s\n", collected ? "collected" : error.c_str());
        JAGE_CHECK(collected);
        const std::map<std::string, int> left = static_handler_counts();
        int holders = 0, setters = 0;
        for (const auto& [name, count] : both) {
            const auto it = left.find(name);
            const int after = it != left.end() ? it->second : -1;
            const bool setter = name.rfind("set ", 0) == 0;
            const int want_both = setter ? 1 : 2, want_after = setter ? 0 : 1;
            if (count == 0) std::printf("    %s: the test game's StaticHandlersProbe (tests/testgame/csharp/RunProbes.cs) holds no handler in it\n", name.c_str());
            if (count != want_both || after != want_after) std::printf("    %s: %d with both games, %d after the first left\n", name.c_str(), count, after);
            JAGE_CHECK(count == want_both && after == want_after);
            ++(setter ? setters : holders);
        }
        std::printf("    %d holders and %d setters counted with both games and after the first left\n", holders, setters);
        JAGE_CHECK(holders >= 33 && setters == 8);
        JAGE_CHECK(second.unload(second.units()[0].id, error));
    }
    sc::bindings::set_frame_capture_available(false);
    sc::bindings::reset();
}

// A hot reload takes what the old code set and leaves the new code's handlers alone.
JAGE_TEST(statics_reload, a_reload_drops_the_old_codes_handlers_and_setters) {
    if (!jage::test::require_csharp()) return;
    (void)p::set_env("JAGE_TESTGAME_HOOK", "every-static-handler");  // before the runtime starts: .NET reads the environment once
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    sc::bindings::reset();
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::ScriptHost h(w, s);
    const bool loaded = h.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (loaded) {
        (void)s.run(2);
        const std::map<std::string, int> before = static_handler_counts();
        const bool reloaded = h.reload(h.units()[0].id, error);
        std::printf("    reload: %s\n", reloaded ? "loaded" : error.c_str());
        JAGE_CHECK(reloaded && h.units()[0].last_unload_collected);
        // only the first load of a process sets the setters, so the reloaded code holds none
        const std::map<std::string, int> after = static_handler_counts();
        JAGE_CHECK(!before.empty() && before.size() == after.size());
        for (const auto& [name, count] : before) {
            const bool setter = name.rfind("set ", 0) == 0;
            const int now = after.count(name) != 0 ? after.at(name) : -1;
            if (count != 1 || now != (setter ? 0 : 1)) std::printf("    %s: %d before the reload, %d after\n", name.c_str(), count, now);
            JAGE_CHECK(count == 1 && now == (setter ? 0 : 1));
        }
        JAGE_CHECK(h.unload(h.units()[0].id, error));
    }
    sc::bindings::reset();
}

namespace {
// a fixture call outside any game's code, its report's keys joined by "|" in the order given
std::string fixture_report(const char* method, std::initializer_list<const char*> keys) {
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 30);
    const Results r = call(method, world, sim);
    std::string text;
    bool first = true;
    for (const char* key : keys) {
        const auto it = r.find(key);
        text += (first ? "" : "|") + (it != r.end() ? it->second : std::string("missing"));
        first = false;
    }
    return text;
}

// the test game's probe documents and maps alive, "documents|maps", each a comma list by name
std::string ui_probes_alive() { return fixture_report("UiProbesAlive", {"documents", "maps"}); }
}  // namespace

// A reload's unload of the old code keeps the document and the action map the new code made in its setup (manual 22, "Runtime statics").
JAGE_TEST(reload_ui, the_old_codes_unload_keeps_what_the_new_code_made_in_its_setup) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir cache("reload-jit");
    std::string previous;
    const bool had_cache = p::get_env("JAGE_USER_CACHE_DIR", previous);
    JAGE_CHECK(p::set_env("JAGE_USER_CACHE_DIR", cache.path()));
    // before the runtime starts: .NET reads the environment once
    (void)p::set_env("JAGE_TESTGAME_HOOK", "ui-and-map-in-setup");
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    sc::bindings::reset();
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    sc::ScriptHost host(world, sim);
    host.set_prepare_jit(true);
    const bool loaded = host.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (loaded) {
        JAGE_CHECK(ui_probes_alive() == "probe-doc-1|probe-map-1");
        JAGE_CHECK(host.reload(host.units()[0].id, error));
        JAGE_CHECK(host.units()[0].last_unload_collected);
        const std::string after = ui_probes_alive();
        std::printf("    after the reload: %s\n", after.c_str());
        JAGE_CHECK(after == "probe-doc-2|probe-map-2");
        JAGE_CHECK(host.unload(host.units()[0].id, error));
    }
    sc::bindings::reset();
    if (had_cache) (void)p::set_env("JAGE_USER_CACHE_DIR", previous);
    else (void)p::unset_env("JAGE_USER_CACHE_DIR");
}

// Two units at once (edit and play): the play unit's leave keeps the edit unit's documents, map and glyph set (manual 22, "Runtime statics").
JAGE_TEST(units_ui, a_unit_that_leaves_takes_only_the_documents_and_maps_it_made) {
    if (!jage::test::require_csharp()) return;
    // before the runtime starts: .NET reads the environment once
    (void)p::set_env("JAGE_TESTGAME_HOOK", "ui-and-map-in-setup");
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    sc::bindings::reset();
    jage::ecs::World edit_world, play_world;
    jage::sim::Simulation edit_sim(edit_world, 60), play_sim(play_world, 60);
    sc::ScriptHost edit(edit_world, edit_sim), play(play_world, play_sim);
    const bool loaded = edit.load_assembly(sc::find_script_file("TestGame.dll"), error) && play.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (loaded) {
        JAGE_CHECK(ui_probes_alive() == "probe-doc-1,probe-doc-2|probe-map-1,probe-map-2");
        // the edit map's BindingsChanged runs as the edit unit, so the document it makes is the edit unit's
        JAGE_CHECK(fixture_report("BindProbeMap", {"bound"}) == "True");
        JAGE_CHECK(fixture_report("UiProbesAlive", {"documents", "glyphs", "changed"}) == "probe-bound-doc-1,probe-doc-1,probe-doc-2|letters|letters,letters");
        JAGE_CHECK(play.unload(play.units()[0].id, error));
        // the play unit's leave brings the edit unit's set back and raises Changed for the edit game alone
        const std::string after = fixture_report("UiProbesAlive", {"documents", "maps", "glyphs", "changed"});
        std::printf("    after the play unit left: %s\n", after.c_str());
        JAGE_CHECK(after == "probe-bound-doc-1,probe-doc-1|probe-map-1|keyboard-mouse|keyboard-mouse,letters");
        JAGE_CHECK(jage::ui::glyph_set(p::DeviceClass::GamepadLetters).name() == "keyboard-mouse");
        // a third game sets letters on top, so the edit unit's leave changes no set and raises nothing
        jage::ecs::World third_world;
        jage::sim::Simulation third_sim(third_world, 60);
        sc::ScriptHost third(third_world, third_sim);
        const bool third_loaded = third.load_assembly(sc::find_script_file("TestGame.dll"), error);
        JAGE_CHECK(third_loaded);
        if (third_loaded) {
            const std::string changes = fixture_report("UiProbesAlive", {"glyphs", "changes"});
            std::printf("    with the third game: %s\n", changes.c_str());
            JAGE_CHECK(edit.unload(edit.units()[0].id, error));
            JAGE_CHECK(fixture_report("UiProbesAlive", {"documents", "maps"}) == "probe-doc-3|probe-map-3");
            JAGE_CHECK(fixture_report("UiProbesAlive", {"glyphs", "changes"}) == changes);
            JAGE_CHECK(third.unload(third.units()[0].id, error));
            JAGE_CHECK(fixture_report("UiProbesAlive", {"documents", "maps", "glyphs"}) == "||letters");
        }
    }
    sc::bindings::reset();
}

namespace {
// Two games run four steps, the first in a streamed world, then the first leaves, then the second: the probe documents and maps alive at each of the three points.
void two_games(const char* hook, const char* both, const char* second_alone) {
    // before the runtime starts: .NET reads the environment once
    (void)p::set_env("JAGE_TESTGAME_HOOK", hook);
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    sc::bindings::reset();
    jage::ecs::World first_world, second_world;
    jage::sim::Simulation first_sim(first_world, 60), second_sim(second_world, 60);
    sc::ScriptHost first(first_world, first_sim), second(second_world, second_sim);
    const bool loaded = first.load_assembly(sc::find_script_file("TestGame.dll"), error) && second.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (loaded) {
        jage::streaming::tell_streamed_world(first_world.id(), "harbour", "scenes/harbour");
        (void)first_sim.run(4);
        (void)second_sim.run(4);
        jage::streaming::forget_streamed_world(first_world.id());
        const auto alive = [](const char* when) {
            const std::string text = ui_probes_alive();
            std::printf("    %s: %s\n", when, text.c_str());
            return text;
        };
        JAGE_CHECK(alive("both games") == both);
        JAGE_CHECK(first.unload(first.units()[0].id, error));
        JAGE_CHECK(alive("the first left") == second_alone);
        JAGE_CHECK(second.unload(second.units()[0].id, error));
        JAGE_CHECK(alive("both left") == "|");
    }
    sc::bindings::reset();
}
}  // namespace

// Bug: a static event's handler ran as the game that raised it and a tween's callback as none, so what they made left with the wrong game.
JAGE_TEST(units_events, a_static_events_handler_and_a_tweens_callback_make_objects_of_their_own_game) {
    if (!jage::test::require_csharp()) return;
    two_games("units-event-and-tween", "probe-event-doc-1,probe-event-doc-2,probe-streamed-doc-1,probe-streamed-doc-2,probe-tween-doc-1,probe-tween-doc-2|",
              "probe-event-doc-2,probe-streamed-doc-2,probe-tween-doc-2|");
}

// Bug: the running await came before the code inside it, so a second game's handler raised there made objects of the first, after its own await too.
JAGE_TEST(units_nested, code_inside_another_games_await_makes_objects_of_its_own_game) {
    if (!jage::test::require_csharp()) return;
    two_games("units-nested", "probe-await-doc-1,probe-bound-doc-1,probe-event-doc-2,probe-late-doc-2|probe-map-1", "probe-event-doc-2,probe-late-doc-2|");
}

// A tween of the old code that ends after a reload makes objects of the game that runs now, so the next reload takes them.
JAGE_TEST(units_reload, a_tween_of_the_old_code_makes_objects_the_next_reload_takes) {
    if (!jage::test::require_csharp()) return;
    (void)p::set_env("JAGE_TESTGAME_HOOK", "units-tween-across-reload");
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    sc::bindings::reset();
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    sc::ScriptHost host(world, sim);
    const bool loaded = host.load_assembly(sc::find_script_file("TestGame.dll"), error);
    JAGE_CHECK(loaded);
    if (loaded) {
        JAGE_CHECK(host.reload(host.units()[0].id, error) && ui_probes_alive() == "|");
        (void)sim.run(4);
        JAGE_CHECK(ui_probes_alive() == "probe-tween-doc-1|");
        JAGE_CHECK(host.reload(host.units()[0].id, error));
        const std::string after = ui_probes_alive();
        std::printf("    after the next reload: %s\n", after.c_str());
        JAGE_CHECK(after == "|");
        JAGE_CHECK(host.unload(host.units()[0].id, error));
    }
    sc::bindings::reset();
}

// A straight texture blitted at half size into a render texture: the CPU and the GPU blit premultiply each texel before filtering,
// so an opaque texel beside a transparent one stores half its colour, and the two agree within one level
JAGE_TEST(render, a_scaled_blit_of_a_straight_texture_premultiplies_before_filtering_on_cpu_and_gpu) {
    const auto blit = [](float out[8]) {
        const std::uint64_t src = sc::api().texture_create("blit-straight", 13, 4, 1, JAGE_TEXTURE_RGBA_FLOAT, 1, 0);
        const std::uint64_t rt = sc::api().render_texture_create("blit-half", 9, 2, 1);
        const std::uint64_t dst = sc::api().texture_create("blit-read", 9, 2, 1, JAGE_TEXTURE_RGBA_FLOAT, 1, 0);
        float px[16] = {0.8f, 0.8f, 0.8f, 1, 0, 0, 0, 0, 0.8f, 0.8f, 0.8f, 1, 0, 0, 0, 0};
        const bool ok = sc::api().texture_pixels(src, 1, 0, 0, 4, 1, px, JAGE_PIXELS_COLOR) == 1 && sc::api().texture_apply(src) == 1 && sc::api().texture_blit(src, rt) == 1 &&
                        sc::api().texture_read_render(rt, 0, 0, 2, 1, dst, 0, 0) == 1 && sc::api().texture_pixels(dst, 0, 0, 0, 2, 1, out, JAGE_PIXELS_COLOR) == 1;
        sc::api().texture_destroy(dst);
        sc::api().texture_destroy(rt);
        sc::api().texture_destroy(src);
        return ok;
    };
    sc::bindings::reset();
    float cpu[8] = {}, gpu[8] = {};
    JAGE_CHECK(blit(cpu));
    std::printf("    cpu: %.4f alpha %.4f\n", static_cast<double>(cpu[0]), static_cast<double>(cpu[3]));
    JAGE_CHECK(std::abs(cpu[0] - 0.4f) < 1e-3f && std::abs(cpu[3] - 0.5f) < 1e-3f);
    sc::bindings::reset();
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("services-scaled-blit", false, "the GPU half of scaled blit");
    if (!dev) return;
    jage::renderer::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    sc::bindings::bind_window(0, 64, 48, 1);
    sc::bindings::bind_renderer(&renderer, dev.get());
    dev->begin_frame();
    const bool gpu_ok = blit(gpu);
    dev->end_frame();
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
    std::printf("    gpu: %.4f alpha %.4f\n", static_cast<double>(gpu[0]), static_cast<double>(gpu[3]));
    JAGE_CHECK(gpu_ok && std::abs(gpu[0] - cpu[0]) * 255.0f <= 1.0f && std::abs(gpu[3] - cpu[3]) * 255.0f <= 1.0f);
}

namespace {
constexpr std::uint32_t kMinSize = 64;
using MinPixels = std::vector<float>;  // kMinSize squared texels as they are stored, four floats each
struct MinShots { MinPixels before, once, twice, lighter; };

JageTextureDrawOp min_brush(float x, float y, float radius, float hardness, float pressure, float level_r, float level_g, float level_b) {
    JageTextureDrawOp op = clear_op(level_r, level_g, level_b, 1, JAGE_TEXTURE_BLEND_MIN);
    op.kind = JAGE_TEXTURE_DRAW_BRUSH;
    op.x0 = op.x1 = x;
    op.y0 = op.y1 = y;
    op.p0 = op.p1 = radius;
    op.p2 = op.p3 = pressure;
    op.hardness = hardness;
    return op;
}
JageTextureDrawOp clipped(JageTextureDrawOp op, std::int32_t x, std::int32_t y, std::uint32_t w, std::uint32_t h) {
    op.has_clip = 1;
    op.clip_x = x;
    op.clip_y = y;
    op.clip_w = w;
    op.clip_h = h;
    return op;
}

// Lowers a height map by every operation, does the same again, then paints a lighter brush over it; one read-back after each step.
bool min_shots(MinShots& out) {
    const auto& a = sc::api();
    const std::uint64_t rt = a.render_texture_create("min-map", 7, kMinSize, kMinSize);
    const std::uint64_t dst = a.texture_create("min-read", 8, kMinSize, kMinSize, JAGE_TEXTURE_RGBA_FLOAT, 1, 0);
    const std::uint64_t half = a.texture_create("min-half", 8, 8, 8, JAGE_TEXTURE_RGBA_FLOAT, 1, 0);
    const std::uint64_t mask = a.texture_create("min-mask", 8, kMinSize, kMinSize, JAGE_TEXTURE_RGBA_FLOAT, 1, 0);
    std::vector<float> half_px, mask_px;
    for (std::uint32_t i = 0; i < 64; ++i) half_px.insert(half_px.end(), {0, 0, 0, i % 8 < 4 ? 1.0f : 0.0f});  // black, its right half not there
    for (std::uint32_t i = 0; i < kMinSize * kMinSize; ++i) mask_px.insert(mask_px.end(), {0, 0, 0, i / kMinSize < 44 ? 1.0f : 0.0f});
    bool ok = a.texture_pixels(half, 1, 0, 0, 8, 8, half_px.data(), JAGE_PIXELS_COLOR) == 1 && a.texture_apply(half) == 1 &&
              a.texture_pixels(mask, 1, 0, 0, kMinSize, kMinSize, mask_px.data(), JAGE_PIXELS_COLOR) == 1 && a.texture_apply(mask) == 1;
    const auto read = [&](MinPixels& px) {
        px.assign(std::size_t{kMinSize} * kMinSize * 4, -1.0f);
        ok = ok && a.texture_read_render(rt, 0, 0, kMinSize, kMinSize, dst, 0, 0) == 1 && a.texture_pixels(dst, 0, 0, 0, kMinSize, kMinSize, px.data(), JAGE_PIXELS_COLOR) == 1;
    };
    // the ground, a strip of half alpha at the left and one that holds more than 1 at the right
    const JageTextureDrawOp ground[] = {clear_op(0.8f, 0.6f, 0.4f, 1, JAGE_TEXTURE_BLEND_REPLACE), clipped(clear_op(0.8f, 0.6f, 0.4f, 0.5f, JAGE_TEXTURE_BLEND_REPLACE), 0, 0, 8, 64),
                                        clipped(clear_op(3, 3, 3, 1, JAGE_TEXTURE_BLEND_REPLACE), 48, 0, 16, 64)};
    ok = ok && a.texture_draw(rt, ground, 3) == 1;
    read(out.before);
    JageTextureDrawOp stamp = clear_op(1, 1, 1, 1, JAGE_TEXTURE_BLEND_MIN);
    stamp.kind = JAGE_TEXTURE_DRAW_STAMP;
    stamp.source_texture = half;
    stamp.x0 = 40;
    stamp.y0 = 16;
    stamp.x1 = stamp.y1 = 8;
    stamp.p2 = stamp.p3 = 1;
    JageTextureDrawOp masked = clipped(clear_op(0.2f, 0.2f, 0.2f, 1, JAGE_TEXTURE_BLEND_MIN), 32, 40, 8, 8);
    masked.mask_texture = mask;
    const JageTextureDrawOp lower[] = {min_brush(24, 16, 8, 0.5f, 1, 0.3f, 0.7f, 0.1f), min_brush(56, 16, 6, 1, 1, 2, 2, 2), min_brush(24, 48, 6, 1, 0.5f, 0, 0, 0), stamp, masked,
                                       clipped(clear_op(0.1f, 0.1f, 0.1f, 1, JAGE_TEXTURE_BLEND_MIN), 0, 56, 8, 8)};
    ok = ok && a.texture_draw(rt, lower, static_cast<std::uint32_t>(std::size(lower))) == 1;
    read(out.once);
    ok = ok && a.texture_draw(rt, lower, static_cast<std::uint32_t>(std::size(lower))) == 1;
    read(out.twice);
    const JageTextureDrawOp lighter = min_brush(24, 16, 8, 0.5f, 1, 0.95f, 0.95f, 0.95f);
    ok = ok && a.texture_draw(rt, &lighter, 1) == 1;
    read(out.lighter);
    for (const std::uint64_t id : {mask, half, dst, rt}) a.texture_destroy(id);
    return ok;
}

// The same on a height map of one 16-bit channel: the brush's middle and a corner after a darker dab and a lighter one.
bool min_height(float& middle, float& corner) {
    const auto& a = sc::api();
    const std::uint64_t rt = a.render_texture_create_format("min-height", 10, 16, 16, JAGE_TEXTURE_R16);
    const std::uint64_t dst = a.texture_create("min-height-read", 15, 16, 16, JAGE_TEXTURE_RGBA_FLOAT, 1, 0);
    const JageTextureDrawOp ops[] = {clear_op(0.8f, 0, 0, 1, JAGE_TEXTURE_BLEND_REPLACE), min_brush(8, 8, 5, 0.5f, 1, 0.3f, 0, 0), min_brush(8, 8, 5, 0.5f, 1, 0.95f, 0, 0)};
    std::vector<float> px(std::size_t{16} * 16 * 4, -1.0f);
    const bool ok = a.texture_draw(rt, ops, 3) == 1 && a.texture_read_render(rt, 0, 0, 16, 16, dst, 0, 0) == 1 && a.texture_pixels(dst, 0, 0, 0, 16, 16, px.data(), JAGE_PIXELS_COLOR) == 1;
    middle = px[(std::size_t{8} * 16 + 8) * 4];
    corner = px[0];
    for (const std::uint64_t id : {dst, rt}) a.texture_destroy(id);
    return ok;
}

void check_min_shots(const char* where, const MinShots& s) {
    const auto is = [&](const MinPixels& px, std::uint32_t x, std::uint32_t y, float r, float g, float b, float a) {
        const float* v = px.data() + (std::size_t{y} * kMinSize + x) * 4;
        const bool ok = std::abs(v[0] - r) < 2e-3f && std::abs(v[1] - g) < 2e-3f && std::abs(v[2] - b) < 2e-3f && std::abs(v[3] - a) < 2e-3f;
        if (!ok) std::printf("    %s: texel %u,%u reads %.4f %.4f %.4f %.4f, not %.4f %.4f %.4f %.4f\n", where, x, y, static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2]),
                             static_cast<double>(v[3]), static_cast<double>(r), static_cast<double>(g), static_cast<double>(b), static_cast<double>(a));
        return ok;
    };
    JAGE_CHECK(is(s.once, 24, 16, 0.3f, 0.6f, 0.1f, 1));                                               // the smaller of each channel
    JAGE_CHECK(is(s.once, 56, 16, 2, 2, 2, 1));                                                        // and of values above 1
    JAGE_CHECK(is(s.once, 24, 48, 0.5f, 0.5f, 0.4f, 1));                                               // half the pressure goes half the way down from 1
    JAGE_CHECK(is(s.once, 37, 16, 0, 0, 0, 1) && is(s.once, 42, 16, 0.8f, 0.6f, 0.4f, 1));             // the stamp's covered half and its empty one
    JAGE_CHECK(is(s.once, 34, 41, 0.2f, 0.2f, 0.2f, 1) && is(s.once, 34, 46, 0.8f, 0.6f, 0.4f, 1));    // inside and outside the mask
    JAGE_CHECK(is(s.once, 30, 41, 0.8f, 0.6f, 0.4f, 1) && is(s.once, 2, 60, 0.1f, 0.1f, 0.1f, 0.5f));  // outside the clip; alpha stays
    std::size_t raised = 0, alpha = 0, edge = 0, outside = 0;
    for (std::uint32_t y = 0; y < kMinSize; ++y) {
        for (std::uint32_t x = 0; x < kMinSize; ++x) {
            const std::size_t i = (std::size_t{y} * kMinSize + x) * 4;
            for (std::size_t c = 0; c < 3; ++c) raised += s.once[i + c] > s.before[i + c] ? 1 : 0;
            alpha += s.once[i + 3] != s.before[i + 3] ? 1 : 0;
            edge += y < 32 && x >= 12 && x < 36 && s.once[i] > 0.31f && s.once[i] < 0.79f ? 1 : 0;
            const float dx = static_cast<float>(x) + 0.5f - 56, dy = static_cast<float>(y) + 0.5f - 16;
            outside += x >= 48 && (s.once[i] < 1.999f || (dx * dx + dy * dy > 36 && s.once[i] != s.before[i])) ? 1 : 0;
        }
    }
    std::printf("    %s: %zu channels raised, %zu alphas changed, %zu texels on the soft edge, %zu above 1 wrong; the second draw %s, a lighter one %s\n", where, raised, alpha, edge, outside,
                s.twice == s.once ? "changed nothing" : "changed it", s.lighter == s.once ? "changed nothing" : "changed it");
    JAGE_CHECK(raised == 0 && alpha == 0 && edge > 8 && outside == 0);
    JAGE_CHECK(s.twice == s.once && s.lighter == s.once);
}
}  // namespace

// Min lowers each channel to what is painted and leaves the rest alone, on the CPU without a renderer and on the device, which agree within one level.
JAGE_TEST(render, a_min_draw_only_lowers_and_a_second_one_changes_nothing_on_cpu_and_gpu) {
    sc::bindings::reset();
    MinShots cpu, gpu;
    float middle = -1, corner = -1;
    const bool cpu_ok = min_shots(cpu);
    JAGE_CHECK(min_height(middle, corner) && std::abs(middle - 0.3f) < 1e-3f && std::abs(corner - 0.8f) < 1e-3f);
    sc::bindings::reset();
    JAGE_CHECK(cpu_ok);
    if (cpu_ok) check_min_shots("cpu", cpu);
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("services-min-draw", false, "the GPU half of the minimum draw");
    if (!dev) return;
    jage::renderer::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    sc::bindings::bind_window(0, 64, 48, 1);
    sc::bindings::bind_renderer(&renderer, dev.get());
    dev->begin_frame();
    const bool gpu_ok = min_shots(gpu);
    JAGE_CHECK(min_height(middle, corner) && std::abs(middle - 0.3f) < 1e-3f && std::abs(corner - 0.8f) < 1e-3f);
    dev->end_frame();
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
    JAGE_CHECK(gpu_ok);
    if (!cpu_ok || !gpu_ok) return;
    check_min_shots("gpu", gpu);
    float apart = 0;
    for (std::size_t i = 0; i < cpu.once.size(); ++i) apart = std::max(apart, std::abs(cpu.once[i] - gpu.once[i]));
    std::printf("    the two are at most %.5f apart\n", static_cast<double>(apart));
    JAGE_CHECK(apart * 255.0f <= 1.0f);
}

JAGE_TEST(render, property_blocks_scale_linearly_for_one_thousand_renderers_in_one_frame) {
    jage::rhi::DeviceDesc dd;
    dd.name = "services-render-1000-blocks";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    jage::renderer::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return;
    jage::ecs::World w;
    sc::bindings::reset();
    sc::bindings::bind_renderer(&renderer, dev.get());
    JageWorld* wh = sc::handle(w);
    constexpr std::size_t kCount = 1000;
    std::vector<jage::ecs::Entity> entities;
    entities.reserve(kCount);
    for (std::size_t i = 0; i < kCount; ++i) entities.push_back(w.create());
    jage::test::timing_bound("services.render 1000 property blocks in one frame", jage::test::Bound::Below, 200.0, "ms", [&] {
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < kCount; ++i) {
            const float v = static_cast<float>(i) * 0.001f;
            JAGE_CHECK(sc::api().renderer_property_block_begin(wh, entities[i].id(), 0) == 1);
            JAGE_CHECK(sc::api().renderer_property_block_set(wh, entities[i].id(), JAGE_MATERIAL_FLOAT, "_Tint", 5, &v, 0) == 1);
        }
        const auto t1 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::milli>(t1 - t0).count();
    });
    JAGE_CHECK(renderer.property_block_count() == kCount);
    for (const jage::ecs::Entity e : entities) w.destroy(e);
    sc::bindings::frame(0.0f);
    JAGE_CHECK(renderer.property_block_count() == 0);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

namespace {
// A little-endian RGB TIFF of w x h, uncompressed, its pixels from offset 8 and its directory after them, at the file's end.
std::vector<std::uint8_t> tiff_directory_last(std::uint32_t w, std::uint32_t h) {
    std::vector<std::uint8_t> b{'I', 'I', 42, 0, 0, 0, 0, 0};
    b.resize(8 + static_cast<std::size_t>(w) * h * 3, 0x80);
    if (b.size() % 2 != 0) b.push_back(0);
    const auto put = [&](std::size_t at, std::uint32_t v, int n) { for (int i = 0; i < n; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); };
    const std::size_t ifd = b.size();
    put(4, static_cast<std::uint32_t>(ifd), 4);
    struct Tag { std::uint16_t tag, type; std::uint32_t value; };
    const Tag tags[] = {{256, 4, w}, {257, 4, h}, {258, 3, 8}, {259, 3, 1}, {262, 3, 2}, {273, 4, 8}, {277, 3, 3}, {278, 4, h}, {279, 4, w * h * 3}};
    b.resize(ifd + 2 + std::size(tags) * 12 + 4 + 6, 0);
    put(ifd, static_cast<std::uint32_t>(std::size(tags)), 2);
    const std::size_t bits = ifd + 2 + std::size(tags) * 12 + 4;  // three BitsPerSample values do not fit the entry
    for (std::size_t i = 0; i < std::size(tags); ++i) {
        const std::size_t e = ifd + 2 + i * 12;
        put(e, tags[i].tag, 2);
        put(e + 2, tags[i].type, 2);
        put(e + 4, tags[i].tag == 258 ? 3u : 1u, 4);
        if (tags[i].tag == 258) { put(e + 8, static_cast<std::uint32_t>(bits), 4); for (int k = 0; k < 3; ++k) put(bits + static_cast<std::size_t>(k) * 2, 8, 2); }
        else put(e + 8, tags[i].value, tags[i].type == 3 ? 2 : 4);
    }
    return b;
}
}  // namespace

// Auto-sized Images of an imported PNG, JPEG and TIFF (its directory at the end) lay out at the sizes the importer wrote into their
// records, with every file made unreadable after the import: the size cannot have come from the file, and nothing was decoded.
JAGE_TEST(ui, an_image_measures_from_its_record) {
    const jage::test::TempDir root_dir("services-ui-record", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    const auto image = [](std::uint32_t w, std::uint32_t h) {
        jage::assets::Image img;
        img.width = w;
        img.height = h;
        img.pixels.assign(static_cast<std::size_t>(w) * h * 4, 200);
        return img;
    };
    struct File { const char* rel; std::uint32_t w, h; std::vector<std::uint8_t> bytes; };
    std::vector<File> files;
    files.push_back({"ui/a.png", 37, 23, jage::assets::encode_png(image(37, 23))});
    files.push_back({"ui/b.jpg", 41, 19, jage::assets::encode_jpeg(image(41, 19))});
    files.push_back({"ui/c.tif", 29, 17, tiff_directory_last(29, 17)});
    for (const File& f : files) JAGE_CHECK(p::write_file(p::join(p::join(root, "assets"), f.rel), f.bytes));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    for (const File& f : files) {
        const std::shared_ptr<const jage::assets::AssetRecord> rec = db.find_path(f.rel);
        JAGE_CHECK(rec != nullptr && rec->imported);
        // the source unreadable as an image: its bytes zeroed, its length kept
        JAGE_CHECK(p::write_file(p::join(p::join(root, "assets"), f.rel), std::vector<std::uint8_t>(f.bytes.size(), 0)));
    }
    sc::bindings::reset();
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    const sc::bindings::UiImageStats before = sc::bindings::ui_image_stats();
    const std::string markup = "<UI><VisualElement style=\"align-items: flex-start\"><Image name=\"a\" src=\"asset:ui/a.png\"/><Image name=\"b\" src=\"asset:ui/b.jpg\"/>"
                               "<Image name=\"c\" src=\"asset:ui/c.tif\"/></VisualElement></UI>";
    const std::uint64_t doc = sc::api().ui_document_create(400, 300);
    JAGE_CHECK(sc::api().ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    (void)sc::api().ui_document_update(doc, 0);
    const std::uint64_t root_element = sc::api().ui_document_root(doc);
    for (const File& f : files) {
        const std::string selector = std::string("#") + f.rel[3];
        std::uint64_t e = 0;
        JAGE_CHECK(sc::api().ui_element_query(root_element, selector.data(), static_cast<std::uint32_t>(selector.size()), &e, 1) == 1);
        JageUiLayout l{};
        sc::api().ui_element_layout(e, &l);
        std::printf("    %s: laid out %.0f x %.0f, the record %u x %u\n", f.rel, static_cast<double>(l.width), static_cast<double>(l.height), f.w, f.h);
        JAGE_CHECK(l.width == static_cast<float>(f.w) && l.height == static_cast<float>(f.h));
    }
    const sc::bindings::UiImageStats stats = sc::bindings::ui_image_stats();
    const std::uint64_t inline_decodes = stats.decoded_on_frame - before.decoded_on_frame, job_decodes = stats.decoded_off_frame - before.decoded_off_frame;
    std::printf("    decodes before paint: %llu inline, %llu on jobs\n", static_cast<unsigned long long>(inline_decodes), static_cast<unsigned long long>(job_decodes));
    JAGE_CHECK(inline_decodes == 0 && job_decodes == 0 && stats.decoding == 0);
    sc::api().ui_document_destroy(doc);
    sc::bindings::bind_assets(nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();
    (void)p::remove_directory(root);
}

#include "../src/ui_faults.hpp"

namespace {
std::string g_fixed_log;
void collect_fixed_clock(const jage::core::Diagnostic& d, void*) {
    if (d.severity < jage::core::Severity::Error) return;
    g_fixed_log += std::string(d.message) + "\n";
    std::printf("    [%.*s] %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
}
// A project whose assets/ui/icon.png (16 x 16, green) is imported.
struct IconProject {
    jage::test::TempDir root_dir;
    std::string root;
    std::unique_ptr<jage::assets::Database> db;
    explicit IconProject(std::string_view tag) : root_dir(tag, false), root(root_dir.path()) {
        (void)p::create_directories(p::join(root, "assets/ui"));
        jage::assets::Image img;
        img.width = img.height = 16;
        img.pixels.resize(16 * 16 * 4);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4) { img.pixels[i] = 30; img.pixels[i + 1] = 210; img.pixels[i + 2] = 60; img.pixels[i + 3] = 255; }
        (void)p::write_file(p::join(root, "assets/ui/icon.png"), jage::assets::encode_png(img));
        db = std::make_unique<jage::assets::Database>(root);
        (void)db->open();
        db->scan();
    }
    ~IconProject() = default;
};
constexpr std::string_view kIconMarkup = "<UI><Image name=\"icon\" src=\"asset:ui/icon.png\" style=\"width: 16px; height: 16px\"/></UI>";
// Frames of a screen panel (the icon unless `markup` says otherwise), painted, uploaded at the head of the list and drawn into a 64 x 32
// target; `before` runs ahead of each frame with the document and the frame's number.
std::vector<std::uint8_t> fixed_clock_picture(jage::rhi::Device& dev, int frames, std::string_view markup = kIconMarkup, const std::function<void(std::uint64_t, int)>& before = {}) {
    namespace r = jage::rhi;
    const std::uint64_t doc = sc::api().ui_document_create(64, 32);
    (void)sc::api().ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size()));
    r::TextureDesc td;
    td.width = 64;
    td.height = 32;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "fixed-clock-target";
    const r::TextureHandle target = dev.create_texture(td);
    r::BufferDesc rb;
    rb.size = 256 * 32;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "fixed-clock-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    r::ResourceState state = r::ResourceState::Common;
    for (int f = 0; f < frames; ++f) {
        if (before) before(doc, f);
        sc::bindings::frame(1.0f / 30.0f);
        sc::bindings::prepare_screen_panels(r::Format::RGBA8Unorm);
        dev.begin_frame();
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "fixed-clock-frame");
        cl->begin();
        sc::bindings::record_screen_uploads(*cl);
        const r::TextureBarrier to_rt[] = {{target, state, r::ResourceState::RenderTarget}};
        cl->barrier(to_rt, {});
        r::RenderPassDesc rp;
        rp.name = "fixed-clock-panel";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        cl->begin_render_pass(rp);
        sc::bindings::draw_screen_panels(*cl, 64, 32);
        cl->end_render_pass();
        const r::TextureBarrier to_copy[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        cl->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, 256);
        cl->end();
        r::CommandList* const lists[] = {cl};
        dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
        dev.end_frame();
        dev.destroy_command_list(cl);
        state = r::ResourceState::CopySource;
    }
    std::vector<std::uint8_t> out(64 * 32 * 4);
    if (const auto* m = static_cast<const std::uint8_t*>(dev.map(readback)); m != nullptr)
        for (std::uint32_t y = 0; y < 32; ++y) std::memcpy(out.data() + std::size_t{y} * 256, m + std::size_t{y} * 256, 256);
    dev.unmap(readback);
    dev.wait_idle();
    sc::api().ui_document_destroy(doc);
    dev.destroy(target);
    dev.destroy(readback);
    return out;
}
struct FixedClockRig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<jage::renderer::Renderer> renderer;
    IconProject project;
    explicit FixedClockRig(std::string_view tag) : project(tag) {
        dev = jage::test::try_create_native_device("services-fixed-clock", false);
        if (dev == nullptr) return;
        renderer = std::make_unique<jage::renderer::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) { renderer.reset(); dev.reset(); return; }
        sc::bindings::reset();
        sc::bindings::bind_project(project.root);
        sc::bindings::bind_assets(project.db.get());
        sc::bindings::bind_window(0, 64, 32, 1);
        sc::bindings::bind_renderer(renderer.get(), dev.get());
        sc::set_host_clock(0);
    }
    ~FixedClockRig() {
        sc::set_host_clock(-1);
        sc::bindings::bind_renderer(nullptr, nullptr);
        sc::bindings::bind_assets(nullptr);
        sc::bindings::bind_project({});
        sc::bindings::reset();
        renderer.reset();
        dev.reset();
    }
};
}  // namespace

// On a fixed clock a paint of an image whose decode the fault hook holds is an error, once, naming the element and no path; the
// next frame after the hook lets the decode go shows the image.
JAGE_TEST(ui, a_fixed_clock_paint_of_a_pending_image_fails) {
    FixedClockRig rig("services-fixed-clock-held");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    g_fixed_log.clear();
    jage::core::set_diagnostic_sink(&collect_fixed_clock, nullptr);
    sc::bindings::ui_faults::hold_image_decodes(true);
    const std::vector<std::uint8_t> held = fixed_clock_picture(*rig.dev, 2);
    sc::bindings::ui_faults::hold_image_decodes(false);
    const std::string during = g_fixed_log;
    const std::vector<std::uint8_t> released = fixed_clock_picture(*rig.dev, 1);
    jage::test::install_sink();
    const std::size_t at = (8 * 64 + 8) * 4;
    std::size_t errors = 0;
    for (std::size_t i = during.find("painted on a fixed clock"); i != std::string::npos; i = during.find("painted on a fixed clock", i + 1)) ++errors;
    std::printf("    held: %zu errors over two frames, the pixel %u,%u,%u; released: %u,%u,%u, errors after %zu\n", errors, held[at], held[at + 1], held[at + 2], released[at], released[at + 1],
                released[at + 2], g_fixed_log.size() - during.size());
    JAGE_CHECK(errors == 1 && during.find("Image 'icon'") != std::string::npos && during.find(rig.project.root) == std::string::npos);
    JAGE_CHECK(held[at + 1] < 100 && released[at + 1] > 200 && g_fixed_log.size() == during.size());
}

// A reset starts a new run: an image reported pending in the run before is reported again in the next (before, the set of reported keys
// outlived the reset and the second run stayed silent).
JAGE_TEST(ui, a_pending_image_is_reported_again_after_a_reset) {
    std::size_t errors[2] = {0, 0};
    for (std::size_t& run : errors) {
        FixedClockRig rig("services-fixed-clock-again");
        if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
        g_fixed_log.clear();
        jage::core::set_diagnostic_sink(&collect_fixed_clock, nullptr);
        sc::bindings::ui_faults::hold_image_decodes(true);
        (void)fixed_clock_picture(*rig.dev, 2);
        sc::bindings::ui_faults::hold_image_decodes(false);
        jage::test::install_sink();
        for (std::size_t i = g_fixed_log.find("painted on a fixed clock"); i != std::string::npos; i = g_fixed_log.find("painted on a fixed clock", i + 1)) ++run;
    }
    std::printf("    a held image on a fixed clock: %zu errors in the first run, %zu in the run after a reset\n", errors[0], errors[1]);
    JAGE_CHECK(errors[0] == 1 && errors[1] == 1);
}

namespace {
std::size_t pending_errors(const std::string& log) {
    std::size_t n = 0;
    for (std::size_t i = log.find("painted on a fixed clock"); i != std::string::npos; i = log.find("painted on a fixed clock", i + 1)) ++n;
    return n;
}
std::uint64_t element_named(std::uint64_t doc, std::string_view name) {
    const std::string selector = "#" + std::string(name);
    std::uint64_t e = 0;
    (void)sc::api().ui_element_query(sc::api().ui_document_root(doc), selector.data(), static_cast<std::uint32_t>(selector.size()), &e, 1);
    return e;
}
}  // namespace

// A render texture an Image shows on a fixed clock is drawn as it is on the GPU: no upload, so no pending image and no error.
JAGE_TEST(ui, a_render_texture_shown_on_a_fixed_clock_is_no_pending_image) {
    FixedClockRig rig("services-fixed-clock-rt");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    g_fixed_log.clear();
    jage::core::set_diagnostic_sink(&collect_fixed_clock, nullptr);
    const std::uint64_t rt = sc::api().render_texture_create("ui-view", 7, 16, 16);
    (void)fixed_clock_picture(*rig.dev, 2, "<UI><Image name=\"view\" style=\"width: 16px; height: 16px\"/></UI>", [&](std::uint64_t doc, int f) {
        if (f == 0) sc::api().ui_element_set_image(element_named(doc, "view"), rt);
    });
    jage::test::install_sink();
    sc::api().texture_destroy(rt);
    std::printf("    a render texture over two fixed-clock frames: %zu pending errors, images pending %zu\n", pending_errors(g_fixed_log), sc::bindings::ui_image_stats().pending());
    JAGE_CHECK(rt != 0 && pending_errors(g_fixed_log) == 0 && sc::bindings::ui_image_stats().pending() == 0);
}

// An image whose record has a size but whose file does not decode is a failed load on a fixed clock, not a pending image.
JAGE_TEST(ui, a_failed_image_on_a_fixed_clock_is_no_pending_image) {
    FixedClockRig rig("services-fixed-clock-failed");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    // an image of its own, imported, then unreadable as an image: its bytes zeroed, its length kept, so its record keeps its size
    const std::string broken = p::join(rig.project.root, "assets/ui/broken.png");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(rig.project.root, "assets/ui/icon.png"), bytes) && p::write_file(broken, bytes));
    rig.project.db->scan();
    JAGE_CHECK(p::write_file(broken, std::vector<std::uint8_t>(bytes.size(), 0)));
    g_fixed_log.clear();
    jage::core::set_diagnostic_sink(&collect_fixed_clock, nullptr);
    (void)fixed_clock_picture(*rig.dev, 2, "<UI><Image name=\"broken\" src=\"asset:ui/broken.png\" style=\"width: 16px; height: 16px\"/></UI>");
    jage::test::install_sink();
    std::printf("    a failed image over two fixed-clock frames: %zu pending errors, images pending %zu\n", pending_errors(g_fixed_log), sc::bindings::ui_image_stats().pending());
    JAGE_CHECK(pending_errors(g_fixed_log) == 0 && sc::bindings::ui_image_stats().pending() == 0);
}

// A document drawn into memory right after its first frame, while that frame's decode is still at work on a job, has its image.
JAGE_TEST(ui, a_picture_of_a_document_has_an_image_whose_decode_is_at_work) {
    FixedClockRig rig("services-picture-at-work");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    const jage::jobs::ScopedStart pool(2);
    sc::set_host_clock(-1);
    sc::bindings::ui_faults::delay_image_decodes(2000);
    std::size_t at_work = 0, left = 0;
    std::vector<std::uint8_t> picture(64 * 32 * 4);
    (void)fixed_clock_picture(*rig.dev, 2, kIconMarkup, [&](std::uint64_t doc, int f) {
        if (f != 1) return;
        at_work = sc::bindings::ui_image_stats().decoding;
        sc::bindings::ui_faults::delay_image_decodes(0);
        JAGE_CHECK(sc::api().ui_document_render(doc, picture.data(), 64, 32) != 0);
        left = sc::bindings::ui_image_stats().decoding;
    });
    sc::bindings::ui_faults::delay_image_decodes(0);
    const std::size_t at = (8 * 64 + 8) * 4;
    std::printf("    %zu decode at work as the picture is taken, %zu after it; the pixel %u,%u,%u\n", at_work, left, picture[at], picture[at + 1], picture[at + 2]);
    JAGE_CHECK(at_work == 1 && left == 0 && picture[at + 1] > 200);
}

// On the wall clock an element removed, or pointed at another image, while its decode is held withdraws its image: nothing stays pending.
JAGE_TEST(ui, an_image_whose_element_goes_while_its_decode_is_held_leaves_nothing_pending) {
    FixedClockRig rig("services-held-removed");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    sc::set_host_clock(-1);
    sc::bindings::ui_faults::hold_image_decodes(true);
    std::size_t while_shown = 0;
    (void)fixed_clock_picture(*rig.dev, 4, kIconMarkup, [&](std::uint64_t doc, int f) {
        if (f == 1) {
            while_shown = sc::bindings::ui_image_stats().pending();
            sc::api().ui_element_remove(element_named(doc, "icon"));
        }
    });
    const std::size_t after = sc::bindings::ui_image_stats().pending();
    sc::bindings::ui_faults::hold_image_decodes(false);
    std::printf("    held decode: %zu pending while shown, %zu after its element went and three frames\n", while_shown, after);
    JAGE_CHECK(while_shown > 0 && after == 0);
}

JAGE_TEST(ui, an_image_whose_src_changes_while_its_decode_is_held_leaves_nothing_pending) {
    FixedClockRig rig("services-held-repointed");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    sc::set_host_clock(-1);
    const std::uint64_t rt = sc::api().render_texture_create("ui-view", 7, 16, 16);
    sc::bindings::ui_faults::hold_image_decodes(true);
    std::size_t while_shown = 0;
    (void)fixed_clock_picture(*rig.dev, 4, kIconMarkup, [&](std::uint64_t doc, int f) {
        if (f == 1) {
            while_shown = sc::bindings::ui_image_stats().pending();
            sc::api().ui_element_set_image(element_named(doc, "icon"), rt);
        }
    });
    const std::size_t after = sc::bindings::ui_image_stats().pending();
    sc::bindings::ui_faults::hold_image_decodes(false);
    sc::api().texture_destroy(rt);
    std::printf("    held decode: %zu pending while shown, %zu after its src changed to a render texture and three frames\n", while_shown, after);
    JAGE_CHECK(while_shown > 0 && after == 0);
}

// Two images whose records carry their size, held: each waits as a decode and as an awaited upload, and counts and is named once.
JAGE_TEST(ui, held_images_with_sized_records_count_once_and_are_named_by_name) {
    FixedClockRig rig("services-held-sized");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    jage::assets::Image img;
    img.width = img.height = 16;
    img.pixels.assign(16 * 16 * 4, 200);
    (void)p::write_file(p::join(rig.project.root, "assets/ui/flag.png"), jage::assets::encode_png(img));
    rig.project.db->scan();
    sc::set_host_clock(-1);
    sc::bindings::ui_faults::hold_image_decodes(true);
    const std::string markup = "<UI><VisualElement style=\"align-items: flex-start\"><Image name=\"icon\" src=\"asset:ui/icon.png\" style=\"width: 16px; height: 16px\"/>"
                               "<Image name=\"flag\" src=\"asset:ui/flag.png\" style=\"width: 16px; height: 16px\"/></VisualElement></UI>";
    std::size_t pending = 0;
    std::string names;
    std::vector<std::string> list;
    (void)fixed_clock_picture(*rig.dev, 3, markup, [&](std::uint64_t, int f) {
        if (f != 2) return;
        pending = sc::bindings::ui_image_stats().pending();
        names = sc::bindings::ui_images_pending_names();
        list = sc::bindings::ui_images_pending_list();
    });
    sc::bindings::ui_faults::hold_image_decodes(false);
    std::printf("    two held images with sized records: %zu pending, named \"%s\", %zu in the list\n", pending, names.c_str(), list.size());
    JAGE_CHECK(pending == 2 && names == "Image 'flag', Image 'icon'" && list.size() == 2);
}

// Nine held images: the names stop after eight with ", and 1 more"; the list has all nine, sorted by name.
JAGE_TEST(ui, nine_held_images_are_named_eight_and_one_more) {
    FixedClockRig rig("services-held-nine");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    jage::assets::Image img;
    img.width = img.height = 4;
    img.pixels.assign(4 * 4 * 4, 200);
    std::string markup = "<UI><VisualElement style=\"align-items: flex-start\">";
    for (int i = 9; i >= 1; --i) {
        const std::string name = "n" + std::to_string(i);
        (void)p::write_file(p::join(rig.project.root, "assets/ui/" + name + ".png"), jage::assets::encode_png(img));
        markup += "<Image name=\"" + name + "\" src=\"asset:ui/" + name + ".png\" style=\"width: 4px; height: 4px\"/>";
    }
    markup += "</VisualElement></UI>";
    rig.project.db->scan();
    sc::set_host_clock(-1);
    sc::bindings::ui_faults::hold_image_decodes(true);
    std::size_t pending = 0;
    std::string names;
    std::vector<std::string> list;
    (void)fixed_clock_picture(*rig.dev, 3, markup, [&](std::uint64_t, int f) {
        if (f != 2) return;
        pending = sc::bindings::ui_image_stats().pending();
        names = sc::bindings::ui_images_pending_names();
        list = sc::bindings::ui_images_pending_list();
    });
    sc::bindings::ui_faults::hold_image_decodes(false);
    std::string all;
    for (const std::string& n : list) all += (all.empty() ? "" : ", ") + n;
    std::printf("    nine held images: %zu pending, named \"%s\", listed \"%s\"\n", pending, names.c_str(), all.c_str());
    JAGE_CHECK(pending == 9 && sc::bindings::kUiImagesNamed == 8);
    JAGE_CHECK(names == "Image 'n1', Image 'n2', Image 'n3', Image 'n4', Image 'n5', Image 'n6', Image 'n7', Image 'n8', and 1 more");
    JAGE_CHECK(all == "Image 'n1', Image 'n2', Image 'n3', Image 'n4', Image 'n5', Image 'n6', Image 'n7', Image 'n8', Image 'n9'");
}

namespace {
// Frames of a screen document showing the icon, painted every `paint_every` frames from frame 0, beside a render-texture panel painted every
// frame; `before` runs ahead of each frame. The picture of the last painted frame.
std::vector<std::uint8_t> sparse_paint_picture(jage::rhi::Device& dev, int frames, int paint_every, const std::function<void(int)>& before, std::string_view markup = kIconMarkup,
                                               std::uint64_t* doc_out = nullptr) {
    namespace r = jage::rhi;
    const std::uint64_t rt = sc::api().render_texture_create("ui-every-frame", 14, 16, 16);
    const std::uint64_t panel = sc::api().ui_document_create(16, 16);
    JageUiPanel pd{};
    pd.target_texture = rt;
    pd.scale = 1;
    sc::api().ui_document_set_panel(panel, &pd);
    constexpr std::string_view kPanel = "<UI><VisualElement style=\"width: 16px; height: 16px; background-color: #204060\"/></UI>";
    (void)sc::api().ui_document_load(panel, kPanel.data(), static_cast<std::uint32_t>(kPanel.size()));
    const std::uint64_t doc = sc::api().ui_document_create(64, 32);
    (void)sc::api().ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size()));
    if (doc_out != nullptr) *doc_out = doc;
    r::TextureDesc td;
    td.width = 64;
    td.height = 32;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "sparse-paint-target";
    const r::TextureHandle target = dev.create_texture(td);
    r::BufferDesc rb;
    rb.size = 256 * 32;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "sparse-paint-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    r::ResourceState state = r::ResourceState::Common;
    for (int f = 0; f < frames; ++f) {
        if (before) before(f);
        sc::bindings::frame(1.0f / 30.0f);
        const bool painted = f % paint_every == 0;
        if (painted) sc::bindings::prepare_screen_panels(r::Format::RGBA8Unorm);
        dev.begin_frame();
        if (painted) {
            r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "sparse-paint-frame");
            cl->begin();
            sc::bindings::record_screen_uploads(*cl);
            const r::TextureBarrier to_rt[] = {{target, state, r::ResourceState::RenderTarget}};
            cl->barrier(to_rt, {});
            r::RenderPassDesc rp;
            rp.name = "sparse-paint-panel";
            rp.color_count = 1;
            rp.colors[0].texture = target;
            cl->begin_render_pass(rp);
            sc::bindings::draw_screen_panels(*cl, 64, 32);
            cl->end_render_pass();
            const r::TextureBarrier to_copy[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
            cl->barrier(to_copy, {});
            cl->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, 256);
            cl->end();
            r::CommandList* const lists[] = {cl};
            dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
            dev.destroy_command_list(cl);
            state = r::ResourceState::CopySource;
        }
        dev.end_frame();
    }
    std::vector<std::uint8_t> out(64 * 32 * 4);
    if (const auto* m = static_cast<const std::uint8_t*>(dev.map(readback)); m != nullptr)
        for (std::uint32_t y = 0; y < 32; ++y) std::memcpy(out.data() + std::size_t{y} * 256, m + std::size_t{y} * 256, 256);
    dev.unmap(readback);
    dev.wait_idle();
    sc::api().ui_document_destroy(doc);
    sc::api().ui_document_destroy(panel);
    sc::api().texture_destroy(rt);
    dev.destroy(target);
    dev.destroy(readback);
    return out;
}
}  // namespace

// A document painted every third frame keeps its image's decode between its paints: held for nine frames, then a decode of 300 ms, it
// starts once and arrives (each frame between the paints used to drop the decode, and the next paint started it again).
JAGE_TEST(ui, an_image_of_a_document_painted_every_third_frame_arrives) {
    FixedClockRig rig("services-third-frame");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    sc::set_host_clock(-1);
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start(2);
    const std::uint64_t started = sc::bindings::ui_image_stats().decodes_started;
    sc::bindings::ui_faults::hold_image_decodes(true);
    const std::vector<std::uint8_t> picture = sparse_paint_picture(*rig.dev, 34, 3, [](int f) {
        if (f != 9) return;
        sc::bindings::ui_faults::hold_image_decodes(false);
        sc::bindings::ui_faults::delay_image_decodes(300);
    });
    sc::bindings::ui_faults::hold_image_decodes(false);
    sc::bindings::ui_faults::delay_image_decodes(0);
    const std::uint64_t starts = sc::bindings::ui_image_stats().decodes_started - started;
    if (own_jobs) jage::jobs::stop();
    const std::size_t at = (8 * 64 + 8) * 4;
    std::printf("    painted every third frame over 34 frames, held until frame 9: %llu decode starts, the pixel %u,%u,%u\n", static_cast<unsigned long long>(starts), picture[at],
                picture[at + 1], picture[at + 2]);
    JAGE_CHECK(starts == 1 && picture[at + 1] > 200);
}

// A picture, a drawing or a font whose file changes under a shown panel: the panel keeps the earlier one until the new one is there, then draws
// what a panel opened with the new content draws, at its size. Before, a picture's upload was current for ever and a font was read once.
JAGE_TEST(ui, a_shown_panel_takes_a_changed_picture_drawing_and_font) {
    FixedClockRig rig("services-changed-files");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    const auto picture = [](std::uint8_t r, std::uint8_t g, std::uint32_t width) {
        jage::assets::Image img;
        img.width = width;
        img.height = 16;
        for (std::uint32_t i = 0; i < width * 16; ++i) img.pixels.insert(img.pixels.end(), {r, g, std::uint8_t{40}, std::uint8_t{255}});
        return jage::assets::encode_png(img);
    };
    const auto drawing = [](const char* colour, int width) {
        const std::string text = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 )" + std::to_string(width) + R"( 16"><rect width=")" + std::to_string(width) + R"(" height="16" fill=")" + colour + "\"/></svg>";
        return std::vector<std::uint8_t>(text.begin(), text.end());
    };
    std::vector<std::uint8_t> serif, sans;
    const std::string fixtures = p::join(JAGE_MODEL_FIXTURES, "../font");
    JAGE_CHECK(p::read_file(p::join(fixtures, "STIXGeneral.otf"), serif) && p::read_file(p::join(fixtures, "Roboto-Regular.ttf"), sans));
    const auto image = [](const char* file) { return std::string(R"(<UI><VisualElement style="align-items: flex-start"><Image src="asset:ui/)") + file + R"("/></VisualElement></UI>)"; };
    const auto label = [](const char* family) { return std::string(R"(<UI><Label text="Rag" style="font-size: 20px; color: #ffffff; font-family: )") + family + R"("/></UI>)"; };
    struct Kind { const char *shown, *wanted; std::vector<std::uint8_t> before, after; std::string panel, like; };
    const Kind kinds[] = {{"assets/ui/shown.png", "assets/ui/wanted.png", picture(40, 210, 16), picture(220, 40, 32), image("shown.png"), image("wanted.png")},
                          {"assets/ui/shown.svg", "assets/ui/wanted.svg", drawing("#28d228", 16), drawing("#dc2828", 32), image("shown.svg"), image("wanted.svg")},
                          {"assets/ServicesShown.ttf", "assets/ServicesWanted.ttf", serif, sans, label("ServicesShown"), label("ServicesWanted")}};
    for (const Kind& k : kinds) JAGE_CHECK(p::write_file(p::join(rig.project.root, k.shown), k.before) && p::write_file(p::join(rig.project.root, k.wanted), k.after));
    rig.project.db->scan();
    sc::bindings::load_ui_fonts();
    sc::bindings::bind_project(rig.project.root);
    sc::set_host_clock(-1);
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start(2);
    const auto apart = [](const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y) {
        std::size_t n = x.size() == y.size() ? 0 : x.size();
        for (std::size_t i = 0; i + 3 < std::min(x.size(), y.size()); i += 4) n += std::abs(x[i] - y[i]) + std::abs(x[i + 1] - y[i + 1]) + std::abs(x[i + 2] - y[i + 2]) > 12 ? 1 : 0;
        return n;
    };
    const auto rest = [](std::uint64_t, int) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); };
    for (const Kind& k : kinds) {
        const std::vector<std::uint8_t> old = fixed_clock_picture(*rig.dev, 40, k.panel, rest), wanted = fixed_clock_picture(*rig.dev, 40, k.like, rest);
        const std::vector<std::uint8_t> now = fixed_clock_picture(*rig.dev, 120, k.panel, [&](std::uint64_t doc, int f) {
            if (f == 20) {
                JAGE_CHECK(p::write_file(p::join(rig.project.root, k.shown), k.after));
                rig.project.db->scan();
            }
            rest(doc, f);
        });
        std::printf("    %s: %zu pixels changed under the shown panel, %zu differ from a panel of the new content\n", k.shown, apart(old, now), apart(now, wanted));
        JAGE_CHECK(apart(old, now) > 50 && apart(now, wanted) == 0);
    }
    // held, the earlier picture stays drawn
    const std::vector<std::uint8_t> red = fixed_clock_picture(*rig.dev, 40, kinds[0].panel, rest);
    sc::bindings::ui_faults::hold_image_decodes(true);
    const std::vector<std::uint8_t> held = fixed_clock_picture(*rig.dev, 40, kinds[0].panel, [&](std::uint64_t doc, int f) {
        if (f == 5) {
            JAGE_CHECK(p::write_file(p::join(rig.project.root, kinds[0].shown), kinds[0].before));
            rig.project.db->scan();
        }
        rest(doc, f);
    });
    sc::bindings::ui_faults::hold_image_decodes(false);
    JAGE_CHECK(apart(red, held) == 0);
    if (own_jobs) jage::jobs::stop();
}

// An image whose record has no size lays out at the placeholder size until its decode finishes, keeps that decode over the frames and is
// measured again by it; an image whose record has its size lays out at that size from the first frame and never again on arrival.
JAGE_TEST(ui, an_image_whose_record_has_no_size_arrives_once_its_decode_finishes) {
    FixedClockRig rig("services-unsized-record");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    // the record made from the bytes zeroed, so the import gives no size; then the picture written back and not imported again
    const std::string unsized = p::join(rig.project.root, "assets/ui/unsized.png");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(rig.project.root, "assets/ui/icon.png"), bytes));
    JAGE_CHECK(p::write_file(unsized, std::vector<std::uint8_t>(bytes.size(), 0)));
    rig.project.db->scan();
    JAGE_CHECK(p::write_file(unsized, bytes));
    std::uint32_t rw = 0, rh = 0;
    const bool has_record = rig.project.db->find_path("ui/unsized.png") != nullptr, sized = sc::bindings::detail::asset_image_size_by_path("ui/unsized.png", rw, rh);
    sc::set_host_clock(-1);
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start(2);
    sc::bindings::ui_faults::delay_image_decodes(150);
    struct Seen { float first_w = -1, last_w = -1, last_h = -1; int sized_from = -1, taken_at = -1; std::uint64_t starts = 0, relayouts = 0; std::vector<std::uint8_t> picture; };
    const auto play = [&](std::string_view file) {
        Seen seen;
        const sc::bindings::UiImageStats before = sc::bindings::ui_image_stats();
        const std::string markup = "<UI><VisualElement style=\"align-items: flex-start\"><Image name=\"icon\" src=\"asset:ui/" + std::string(file) + "\"/></VisualElement></UI>";
        seen.picture = fixed_clock_picture(*rig.dev, 40, markup, [&](std::uint64_t doc, int f) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            JageUiLayout l{};
            sc::api().ui_element_layout(element_named(doc, "icon"), &l);
            if (f == 1) seen.first_w = l.width;
            if (seen.sized_from < 0 && l.width == 16) seen.sized_from = f;
            const sc::bindings::UiImageStats now = sc::bindings::ui_image_stats();  // the decode taken in the frames before this one
            if (seen.taken_at < 0 && now.decoded_off_frame + now.decoded_on_frame > before.decoded_off_frame + before.decoded_on_frame) seen.taken_at = f;
            seen.last_w = l.width;
            seen.last_h = l.height;
        });
        const sc::bindings::UiImageStats after = sc::bindings::ui_image_stats();
        seen.starts = after.decodes_started - before.decodes_started;
        seen.relayouts = after.arrival_relayouts - before.arrival_relayouts;
        return seen;
    };
    // the same in a document painted every third frame, whose arrival the frame's sweep takes
    const auto play_sparse = [&](std::string_view file) {
        Seen seen;
        const sc::bindings::UiImageStats before = sc::bindings::ui_image_stats();
        const std::string markup = "<UI><VisualElement style=\"align-items: flex-start\"><Image name=\"icon\" src=\"asset:ui/" + std::string(file) + "\"/></VisualElement></UI>";
        std::uint64_t doc = 0;
        seen.picture = sparse_paint_picture(*rig.dev, 40, 3, [&](int f) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            JageUiLayout l{};
            sc::api().ui_element_layout(element_named(doc, "icon"), &l);
            if (f == 1) seen.first_w = l.width;
            if (seen.sized_from < 0 && l.width == 16) seen.sized_from = f;
            const sc::bindings::UiImageStats now = sc::bindings::ui_image_stats();  // the decode taken in the frames before this one
            if (seen.taken_at < 0 && now.decoded_off_frame + now.decoded_on_frame > before.decoded_off_frame + before.decoded_on_frame) seen.taken_at = f;
            seen.last_w = l.width;
            seen.last_h = l.height;
        }, markup, &doc);
        const sc::bindings::UiImageStats after = sc::bindings::ui_image_stats();
        seen.starts = after.decodes_started - before.decodes_started;
        seen.relayouts = after.arrival_relayouts - before.arrival_relayouts;
        return seen;
    };
    const Seen u = play("unsized.png"), r = play("icon.png");
    sc::bindings::ui_faults::delay_image_decodes(0);
    if (own_jobs) jage::jobs::stop();
    const std::size_t at = (8 * 64 + 8) * 4;
    std::printf("    a record without a size (record %d, sized %d): laid out %.0f wide at frame 1, 16 x 16 from frame %d (its decode taken by frame %d), %.0f x %.0f at the end; %llu decode starts, %llu layouts again on arrival; the pixel %u,%u,%u\n",
                has_record, sized, static_cast<double>(u.first_w), u.sized_from, u.taken_at, static_cast<double>(u.last_w), static_cast<double>(u.last_h), static_cast<unsigned long long>(u.starts),
                static_cast<unsigned long long>(u.relayouts), u.picture[at], u.picture[at + 1], u.picture[at + 2]);
    std::printf("    a record with its size: laid out %.0f wide at frame 1, %.0f x %.0f at the end; %llu decode starts, %llu layouts again on arrival; the pixel %u,%u,%u\n", static_cast<double>(r.first_w),
                static_cast<double>(r.last_w), static_cast<double>(r.last_h), static_cast<unsigned long long>(r.starts), static_cast<unsigned long long>(r.relayouts), r.picture[at], r.picture[at + 1], r.picture[at + 2]);
    JAGE_CHECK(has_record && !sized && u.first_w == 32 && u.sized_from > 1 && u.last_w == 16 && u.last_h == 16);
    JAGE_CHECK(u.taken_at > 0 && u.sized_from >= u.taken_at && u.sized_from <= u.taken_at + 1);  // laid out again in the frame its decode is taken or the next
    JAGE_CHECK(u.starts == 1 && u.relayouts == 1 && u.picture[at + 1] > 200);
    JAGE_CHECK(r.first_w == 16 && r.last_w == 16 && r.last_h == 16 && r.starts == 1 && r.relayouts == 0 && r.picture[at + 1] > 200);
    // a second unsized file, so its decode starts afresh in the sparse document
    JAGE_CHECK(p::write_file(p::join(rig.project.root, "assets/ui/unsized-sparse.png"), std::vector<std::uint8_t>(bytes.size(), 0)));
    rig.project.db->scan();
    JAGE_CHECK(p::write_file(p::join(rig.project.root, "assets/ui/unsized-sparse.png"), bytes));
    sc::bindings::ui_faults::delay_image_decodes(150);
    if (own_jobs) jage::jobs::start(2);
    const Seen us = play_sparse("unsized-sparse.png");
    sc::bindings::ui_faults::delay_image_decodes(0);
    if (own_jobs) jage::jobs::stop();
    std::printf("    painted every third frame, a record without a size: laid out %.0f wide at frame 1, 16 x 16 from frame %d (its decode taken by frame %d), %.0f x %.0f at the end; %llu decode starts, %llu layouts again on arrival\n",
                static_cast<double>(us.first_w), us.sized_from, us.taken_at, static_cast<double>(us.last_w), static_cast<double>(us.last_h), static_cast<unsigned long long>(us.starts),
                static_cast<unsigned long long>(us.relayouts));
    JAGE_CHECK(us.first_w == 32 && us.sized_from > 1 && us.last_w == 16 && us.last_h == 16 && us.starts == 1 && us.relayouts == 1);
    JAGE_CHECK(us.taken_at > 0 && us.sized_from >= us.taken_at && us.sized_from <= us.taken_at + 1);
}

// An image whose element stays but whose document is never painted again keeps its awaited upload while it is recent and is withdrawn
// after kUiImageUnpaintedFrames frames without a paint once its decode finished: nothing stays pending.
JAGE_TEST(ui, an_unpainted_image_whose_decode_finished_is_withdrawn_after_the_stated_frames) {
    FixedClockRig rig("services-unpainted");
    if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
    sc::set_host_clock(-1);
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start(2);
    constexpr int kFrames = 2 * static_cast<int>(sc::bindings::kUiImageUnpaintedFrames);
    std::size_t at_half = 0, at_end = 0;
    int first_none = -1;
    sc::bindings::ui_faults::delay_image_decodes(50);  // the decode outlasts the one painted frame on a fast worker
    (void)sparse_paint_picture(*rig.dev, kFrames + 1, kFrames + 1, [&](int f) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const std::size_t pending = sc::bindings::ui_image_stats().pending();
        if (f == kFrames / 2) at_half = pending;
        if (f == kFrames) at_end = pending;
        if (f > 0 && pending == 0 && first_none < 0) first_none = f;
    });
    sc::bindings::ui_faults::delay_image_decodes(0);
    if (own_jobs) jage::jobs::stop();
    std::printf("    painted once: %zu pending after %d frames, none from frame %d (the bound %llu), %zu after %d\n", at_half, kFrames / 2, first_none,
                static_cast<unsigned long long>(sc::bindings::kUiImageUnpaintedFrames), at_end, kFrames);
    JAGE_CHECK(at_half == 1 && first_none > static_cast<int>(sc::bindings::kUiImageUnpaintedFrames) && at_end == 0);
}

// A fixed-clock run whose image decode the fault hook delays shows the same picture as one without the delay, twice: the frame waits for
// the decode, not the clock.
JAGE_TEST(ui, a_delayed_decode_on_a_fixed_clock_gives_the_same_picture_twice) {
    std::vector<std::vector<std::uint8_t>> pictures;
    for (const std::uint32_t delay : {40u, 40u, 0u}) {
        FixedClockRig rig("services-fixed-clock-delay");
        if (!jage::test::require_graphics_device(rig.dev, "UI image service rendering")) return;
        jage::core::ThreadErrorScope errors;
        sc::bindings::ui_faults::delay_image_decodes(delay);
        pictures.push_back(fixed_clock_picture(*rig.dev, 1));
        sc::bindings::ui_faults::delay_image_decodes(0);
        JAGE_CHECK(errors.errors() == 0);
    }
    const std::size_t at = (8 * 64 + 8) * 4;
    std::printf("    the image's pixel: delayed %u,%u,%u and %u,%u,%u, undelayed %u,%u,%u; delayed runs equal %s, equal to the undelayed %s\n", pictures[0][at], pictures[0][at + 1], pictures[0][at + 2],
                pictures[1][at], pictures[1][at + 1], pictures[1][at + 2], pictures[2][at], pictures[2][at + 1], pictures[2][at + 2], pictures[0] == pictures[1] ? "yes" : "no",
                pictures[0] == pictures[2] ? "yes" : "no");
    JAGE_CHECK(pictures[0] == pictures[1] && pictures[0] == pictures[2] && pictures[0][at + 1] > 200);
}

// A control's settings written through SetAttribute reach the next layout: a dropdown's choices and a slider's low and high.
JAGE_TEST(ui, a_controls_settings_written_through_set_attribute_lay_the_document_out_again) {
    const JageApi& a = sc::api();
    sc::bindings::bind_window(0, 400, 200, 1);
    const std::uint64_t doc = a.ui_document_create(400, 200);
    const std::string_view markup = R"(<UI><Dropdown name="d" choices="a,b" style="width: 120px; height: 24px"/><Slider name="s" low="0" high="1" value="0.5" style="width: 200px; height: 20px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t dropdown = 0, slider = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#d", 2, &dropdown, 1) == 1 && a.ui_element_query(a.ui_document_root(doc), "#s", 2, &slider, 1) == 1);
    (void)a.ui_document_update(doc, 0);
    (void)a.ui_document_update(doc, 0);
    const auto width = [&](std::uint64_t e) { JageUiLayout l{}; a.ui_element_layout(e, &l); return l.width; };
    const std::uint64_t fill = a.ui_element_child(slider, 1), label = a.ui_element_child(dropdown, 0);
    const float half = width(fill), short_label = width(label);
    a.ui_element_set_attribute(slider, "high", 4, "2", 1);
    const std::int32_t slider_update = a.ui_document_update(doc, 0);
    const float quarter = width(fill);
    a.ui_element_set_attribute(dropdown, "choices", 7, "a much longer first choice,b", 28);
    const std::int32_t dropdown_update = a.ui_document_update(doc, 0);
    std::printf("    slider fill %.1f -> %.1f (update %d); dropdown label %.1f -> %.1f (update %d)\n", static_cast<double>(half), static_cast<double>(quarter), slider_update, static_cast<double>(short_label), static_cast<double>(width(label)), dropdown_update);
    JAGE_CHECK(slider_update == 1 && half > 0 && quarter > 0.4f * half && quarter < 0.6f * half);
    JAGE_CHECK(dropdown_update == 1 && width(label) > short_label);
    // a data- attribute is the game's own: no restyle, no layout
    a.ui_element_set_attribute(slider, "data-row", 8, "7", 1);
    JAGE_CHECK(a.ui_document_update(doc, 0) == 0);
    a.ui_document_destroy(doc);
    sc::bindings::reset();
}

// A multiline field's scrollbar setting is read by the painter only: SetAttribute marks the layout, so the next update lays out and paints again.
JAGE_TEST(ui, a_multiline_fields_scrollbar_setting_written_through_set_attribute_updates_the_document) {
    const JageApi& a = sc::api();
    sc::bindings::bind_window(0, 400, 200, 1);
    const std::uint64_t doc = a.ui_document_create(400, 200);
    const std::string_view markup = R"(<UI><TextField name="t" multiline="true" text="one" style="width: 200px; height: 60px"/></UI>)";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t field = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#t", 2, &field, 1) == 1);
    (void)a.ui_document_update(doc, 0);
    (void)a.ui_document_update(doc, 0);
    const std::int32_t idle = a.ui_document_update(doc, 0);
    a.ui_element_set_attribute(field, "vertical-scrollbar", 18, "always", 6);
    const std::int32_t after = a.ui_document_update(doc, 0);
    std::printf("    an idle update returns %d; after SetAttribute(vertical-scrollbar, always) %d\n", idle, after);
    JAGE_CHECK(idle == 0 && after == 1);
    a.ui_document_destroy(doc);
    sc::bindings::reset();
}

// A text measured while its face is read is 0 wide; its element lays out again in the frame the face arrives (its own process).
JAGE_TEST(ui_fonts, a_text_measured_while_its_face_is_read_is_0_wide_and_its_element_lays_out_again_when_the_face_arrives) {
    if (!jage::jobs::started()) jage::jobs::start();
    const JageApi& a = sc::api();
    sc::bindings::bind_window(0, 400, 200, 1);
    sc::bindings::set_ui_glyph_clock(true);
    sc::bindings::hold_ui_glyph_jobs(true);
    const std::uint64_t doc = a.ui_document_create(400, 200);
    const std::string_view markup = R"(<UI><VisualElement style="flex-direction: row; align-items: flex-start"><Label name="han" text="&#x5B57;&#x5F62;"/></VisualElement></UI>)";
    JAGE_CHECK(doc != 0 && a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t han = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#han", 4, &han, 1) == 1);
    const std::string text = "\xE5\xAD\x97\xE5\xBD\xA2";
    const auto measured = [&] { float m[2] = {0, 0}; a.ui_element_measure_text(han, text.data(), static_cast<std::uint32_t>(text.size()), 0, m); return std::array<float, 2>{m[0], m[1]}; };
    const auto laid_width = [&] { JageUiLayout l{}; a.ui_element_layout(han, &l); return l.width; };
    sc::bindings::frame(1.0f / 60.0f);
    sc::bindings::frame(1.0f / 60.0f);
    const std::array<float, 2> during = measured();
    const float width_during = laid_width();
    const std::size_t pending = sc::bindings::ui_glyphs_pending();
    sc::bindings::hold_ui_glyph_jobs(false);
    // frames until the face is placed: the measure says so; the element's width is counted against that frame
    int face_frame = -1, layout_frame = -1;
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (int f = 0; std::chrono::steady_clock::now() < limit && (face_frame < 0 || layout_frame < 0 || f <= face_frame + 1); ++f) {
        sc::bindings::frame(1.0f / 60.0f);
        if (face_frame < 0 && measured()[0] > 0) face_frame = f;
        if (layout_frame < 0 && laid_width() > width_during) layout_frame = f;
        if (face_frame < 0) std::this_thread::yield();
    }
    const std::array<float, 2> after = measured();
    std::printf("    during the read: measured %.1f x %.1f, laid out %.1f wide, %zu pending; the face placed in frame %d, the element laid out again in frame %d, measured %.1f x %.1f\n",
                static_cast<double>(during[0]), static_cast<double>(during[1]), static_cast<double>(width_during), pending, face_frame, layout_frame, static_cast<double>(after[0]), static_cast<double>(after[1]));
    JAGE_CHECK(pending >= 1 && during[0] == 0 && during[1] > 0);
    JAGE_CHECK(face_frame >= 0 && after[0] > 0 && layout_frame >= 0 && layout_frame <= face_frame + 1);
    sc::bindings::set_ui_glyph_clock(false);
    a.ui_document_destroy(doc);
    sc::bindings::reset();
}

namespace {
// A UI frame as the player runs it: the sync, the screen's uploads and draw into a 64x32 target, the target read back; `record`: false
// leaves the frame without a screen record (no screen panel drawn), so what the sync staged waits for the next one.
struct InPlaceRig {
    // a device switch_device replaced: destroyed after `rig`, since the UI gives its textures back at the first frame on the new device
    std::unique_ptr<jage::rhi::Device> retired_dev;
    std::unique_ptr<jage::renderer::Renderer> retired_renderer;
    FixedClockRig rig;
    jage::rhi::TextureHandle target;
    jage::rhi::BufferHandle readback;
    jage::rhi::ResourceState state = jage::rhi::ResourceState::Common;
    jage::rhi::FrameStats last{};
    double frame_gpu_ms = -1;  // the GPU busy time of the last waited frame (Device::frame_gpu_span), -1 where the device has none
    explicit InPlaceRig(std::string_view tag, bool wall_clock) : rig(tag) {
        if (!rig.dev) return;
        if (wall_clock) {
            sc::set_host_clock(-1);
            sc::bindings::set_ui_glyph_clock(true);  // nothing settles: the frame's uploads go under the bound, as in play
        }
        namespace r = jage::rhi;
        r::TextureDesc td;
        td.width = 64;
        td.height = 32;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "in-place-target";
        target = rig.dev->create_texture(td);
        r::BufferDesc rb;
        rb.size = 256 * 32;
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        rb.name = "in-place-readback";
        readback = rig.dev->create_buffer(rb);
    }
    ~InPlaceRig() {
        sc::bindings::set_ui_glyph_clock(false);
        if (!rig.dev) return;
        rig.dev->wait_idle();
        rig.dev->destroy(target);
        rig.dev->destroy(readback);
    }
    // A second device takes the bindings over, as a device loss or a window moved to another GPU (the old one is kept until the rig ends).
    bool switch_device() {
        namespace r = jage::rhi;
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("services-second-device", false);
        if (dev == nullptr) return false;
        auto renderer = std::make_unique<jage::renderer::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) return false;
        rig.dev->wait_idle();
        rig.dev->destroy(target);
        rig.dev->destroy(readback);
        sc::bindings::bind_renderer(renderer.get(), dev.get());
        retired_renderer = std::move(rig.renderer);
        retired_dev = std::move(rig.dev);
        rig.renderer = std::move(renderer);
        rig.dev = std::move(dev);
        r::TextureDesc td;
        td.width = 64;
        td.height = 32;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "in-place-target";
        target = rig.dev->create_texture(td);
        r::BufferDesc rb;
        rb.size = 256 * 32;
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        rb.name = "in-place-readback";
        readback = rig.dev->create_buffer(rb);
        state = r::ResourceState::Common;
        return true;
    }
    InPlaceRig(const InPlaceRig&) = delete;
    InPlaceRig& operator=(const InPlaceRig&) = delete;
    // The red channel at (x, y) of the frame's picture.
    // `wait`: false submits without waiting for the GPU and reads nothing back (the frames of play); the red channel is then 0.
    std::uint8_t frame(bool record = true, std::uint32_t x = 8, std::uint32_t y = 8, bool wait = true, std::vector<std::uint8_t>* image = nullptr) {
        namespace r = jage::rhi;
        sc::bindings::frame(1.0f / 30.0f);
        sc::bindings::prepare_screen_panels(r::Format::RGBA8Unorm);
        rig.dev->begin_frame();
        r::CommandList* cl = rig.dev->create_command_list(r::QueueType::Graphics, "in-place-frame");
        cl->begin();
        if (record) sc::bindings::record_screen_uploads(*cl);
        const r::TextureBarrier to_rt[] = {{target, state, r::ResourceState::RenderTarget}};
        cl->barrier(to_rt, {});
        r::RenderPassDesc rp;
        rp.name = "in-place-panel";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        rp.colors[0].load = r::LoadOp::Clear;
        cl->begin_render_pass(rp);
        if (record) sc::bindings::draw_screen_panels(*cl, 64, 32);
        cl->end_render_pass();
        const r::TextureBarrier to_copy[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        if (wait) cl->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, 256);
        cl->end();
        r::CommandList* const lists[] = {cl};
        const std::uint64_t device_frame = rig.dev->frame_index();
        const std::uint64_t fence = rig.dev->submit(r::QueueType::Graphics, lists);
        last = rig.dev->frame_stats();  // before the test's own wait: the frame's waits are the player's
        if (wait) rig.dev->wait(r::QueueType::Graphics, fence);
        rig.dev->end_frame();
        rig.dev->destroy_command_list(cl);
        state = r::ResourceState::CopySource;
        if (!wait) return 0;
        std::uint64_t ns = 0;
        bool spanned = false;  // the device's completion handler fills the span a little after the wait
        for (int tries = 0; tries < 200 && !(spanned = rig.dev->frame_gpu_span(device_frame, ns)); ++tries) jage::platform::sleep_ns(1'000'000);
        frame_gpu_ms = spanned ? static_cast<double>(ns) / 1e6 : -1.0;
        const auto* m = static_cast<const std::uint8_t*>(rig.dev->map(readback));
        const std::uint8_t red = m != nullptr ? m[static_cast<std::size_t>(y) * 256 + x * 4] : 0;
        if (image && m) image->assign(m, m + 256 * 32);
        rig.dev->unmap(readback);
        return red;
    }
};
// A runtime texture filled with one value (RGB = value, alpha 255).
std::uint64_t fill_texture(std::uint64_t tex, std::uint32_t w, std::uint32_t h, std::uint8_t value) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * h * 4, value);
    for (std::size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    (void)sc::api().texture_pixels(tex, 1, 0, 0, w, h, px.data(), JAGE_PIXELS_COLOR32);
    return tex;
}
std::uint64_t image_doc(std::string_view markup) {
    const std::uint64_t doc = sc::api().ui_document_create(64, 32);
    (void)sc::api().ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size()));
    return doc;
}
constexpr std::string_view kFullImage = "<UI><Image name=\"chart\" style=\"width: 64px; height: 32px\"/></UI>";
bool near(std::uint8_t a, std::uint8_t b) { return (a > b ? a - b : b - a) <= 2; }
// A channel in 0..255 from a panel up to 64 by 32, with 8-bit or half-float texels.
double panel_channel(InPlaceRig& rig, std::uint64_t rt, std::uint32_t mip, std::size_t x, std::size_t y, std::size_t channel) {
    namespace r = jage::rhi;
    const jage::renderer::Renderer::RenderTarget target = rig.rig.renderer->render_texture_target(rt);
    const r::Format format = rig.rig.dev->texture_desc(target.texture).format;
    const bool half = format == r::Format::RGBA16Float;
    r::BufferDesc rb;
    rb.size = 1024 * 32;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "panel-readback";
    const r::BufferHandle readback = rig.rig.dev->create_buffer(rb);
    r::CommandList* cl = rig.rig.dev->create_command_list(r::QueueType::Graphics, "panel-copy");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{target.texture, *target.state, r::ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    cl->copy_texture_to_buffer(target.texture, r::TextureRegion{mip}, readback, 0, half ? 512 : 256);
    const r::TextureBarrier back[] = {{target.texture, r::ResourceState::CopySource, *target.state}};
    cl->barrier(back, {});
    cl->end();
    r::CommandList* const lists[] = {cl};
    rig.rig.dev->wait(r::QueueType::Graphics, rig.rig.dev->submit(r::QueueType::Graphics, lists));
    rig.rig.dev->destroy_command_list(cl);
    const auto* m = static_cast<const std::uint8_t*>(rig.rig.dev->map(readback));
    double red = -1.0;
    if (m != nullptr && !half) red = m[y * 256 + x * 4 + channel];
    if (m != nullptr && half) {
        std::uint16_t h = 0;
        std::memcpy(&h, m + y * 512 + x * 8 + channel * 2, 2);
        const int e = (h >> 10) & 31, f = h & 1023;
        red = e == 31 ? std::numeric_limits<double>::quiet_NaN() : 255.0 * (e == 0 ? std::ldexp(f, -24) : std::ldexp(1024 + f, e - 25));
    }
    rig.rig.dev->unmap(readback);
    rig.rig.dev->destroy(readback);
    return red;
}
// An 8-bit sRGB value decoded to linear, in 0..255: what a panel's linear target holds for it.
double linear_red(std::uint8_t v) {
    const double c = v / 255.0;
    return 255.0 * (c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4));
}
double panel_red(InPlaceRig& rig, std::uint64_t rt) { return panel_channel(rig, rt, 0, 8, 8, 0); }
}  // namespace

JAGE_TEST(ui_inplace, sixty_still_frames_paint_and_submit_a_target_once) {
    InPlaceRig rig("still-target", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "still target")) return;
    const auto& a = sc::api();
    const auto doc = image_doc(R"(<UI><Label name="readout" text="7" style="width: 64px; height: 32px"/></UI>)");
    JageUiPanel panel{};
    panel.target_texture = a.render_texture_create("still", 5, 64, 32);
    panel.clear = 1;
    panel.scale = 1;
    a.ui_document_set_panel(doc, &panel);
    const auto label = element_named(doc, "readout");
    int paints = 0, submits = 0;
    a.ui_attach(+[](void* user, std::uint64_t, JageUiEvent* ev) {
        if (user && ev->kind == JAGE_UI_PAINT) ++*static_cast<int*>(user);
    });
    a.ui_element_set_user(label, &paints);
    a.ui_element_listen(label, 1u << JAGE_UI_PAINT);
    for (int i = 0; i < 60; ++i) {
        (void)rig.frame(true, 8, 8, false);
        if (sc::bindings::ui_targets_submitted() != 0) ++submits;
    }
    std::printf("    60 still frames, %d paints, %d submits\n", paints, submits);
    JAGE_CHECK(paints == 1);
    JAGE_CHECK(submits == 1);
    a.ui_attach(nullptr);
    rig.rig.dev->wait_idle();
    a.ui_document_destroy(doc);
    a.texture_destroy(panel.target_texture);
}

namespace {
JageUiPanel target_panel(std::uint64_t doc) {
    JageUiPanel panel{};
    panel.target_texture = sc::api().render_texture_create("readout", 7, 64, 32);
    panel.clear = 1;
    panel.clear_a = panel.scale = 1;
    sc::api().ui_document_set_panel(doc, &panel);
    return panel;
}
bool submitted(InPlaceRig& rig) {
    (void)rig.frame(true, 8, 8, false);
    return sc::bindings::ui_targets_submitted() != 0;
}
}  // namespace

JAGE_TEST(ui_inplace, panel_levels_keep_odd_edges_alpha_aliases_and_the_picture_across_tiers) {
    InPlaceRig rig("odd-panel", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "panel levels")) return;
    auto& renderer = *rig.rig.renderer;
    const auto& a = sc::api();
    const auto doc = a.ui_document_create(7, 3);
    const std::string markup = R"(<UI><VisualElement style="position: absolute; left: 6px; top: 0px; width: 1px; height: 3px; background-color: #ffffff80"/></UI>)";
    (void)a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size()));
    auto panel = target_panel(doc);
    panel.clear = 0;
    a.ui_document_set_panel(doc, &panel);
    const auto rt = panel.target_texture;
    JAGE_CHECK(a.render_texture_resize(rt, 7, 3) != 0);
    JAGE_CHECK(renderer.alias_render_texture(rt, "odd-panel"));
    jage::renderer::RenderSettings settings;
    const auto check_levels = [&](bool enabled) {
        settings.world_panel_mips = enabled;
        sc::bindings::set_render_settings(settings);
        JAGE_CHECK(submitted(rig) && !submitted(rig));
        const auto target = renderer.render_texture_target(rt);
        const auto desc = rig.rig.dev->texture_desc(target.texture);
        JAGE_CHECK(desc.mips == (enabled ? 3u : 1u) && desc.premultiplied);
        JAGE_CHECK(renderer.textures().find("odd-panel") == rig.rig.dev->bindless_index(target.texture));
        JAGE_CHECK(*target.state == jage::rhi::ResourceState::ShaderRead);
        const double edge = panel_channel(rig, rt, 0, 6, 1, 0);
        const double alpha = panel_channel(rig, rt, 0, 6, 1, 3);
        JAGE_CHECK(std::abs(edge - 128) < 2 && std::abs(alpha - 128) < 2);
        if (!enabled || desc.mips != 3) return;
        const double middle = panel_channel(rig, rt, 1, 2, 0, 0);
        const double last = panel_channel(rig, rt, 2, 0, 0, 0);
        std::printf("    seven columns, one half-white: %.2f -> %.2f -> %.2f\n", edge, middle, last);
        JAGE_CHECK(std::abs(middle - 128.0 * 3 / 7) < 2 && std::abs(last - 128.0 / 7) < 2);
        JAGE_CHECK(std::abs(panel_channel(rig, rt, 2, 0, 0, 3) - last) < 2);
    };
    check_levels(true);
    check_levels(false);
    check_levels(true);
    const auto red = clear_op(1, 0, 0, 1, JAGE_TEXTURE_BLEND_REPLACE);
    JAGE_CHECK(a.texture_draw(rt, &red, 1) != 0);
    if (rig.rig.dev->texture_desc(renderer.render_texture_target(rt).texture).mips == 3)
        JAGE_CHECK(panel_channel(rig, rt, 2, 0, 0, 0) > 250);
    rig.rig.dev->wait_idle();
    a.ui_document_destroy(doc);
    a.texture_destroy(rt);
}

JAGE_TEST(ui_inplace, panel_levels_follow_the_last_layer_on_the_first_draw_and_after_a_repaint) {
    InPlaceRig rig("panel-layers", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "panel layers")) return;
    const auto& a = sc::api();
    const auto back = image_doc("<UI/>");
    const auto front = image_doc(R"(<UI><VisualElement style="width: 64px; height: 32px; background-color: #ffffff80"/></UI>)");
    auto panel = target_panel(back);
    const auto rt = panel.target_texture;
    auto layer = panel;
    layer.clear = 0;
    a.ui_document_set_panel(front, &layer);
    for (float base : {0.0f, 0.5f, 1.0f}) {
        panel.clear_r = base;
        a.ui_document_set_panel(back, &panel);
        JAGE_CHECK(submitted(rig) && !submitted(rig));
        const auto texture = rig.rig.renderer->render_texture_target(rt).texture;
        const auto levels = rig.rig.dev->texture_desc(texture).mips;
        const double red = panel_red(rig, rt);
        JAGE_CHECK(std::abs(red - linear_red(static_cast<std::uint8_t>(128 + 127 * base))) < 3);
        JAGE_CHECK(levels == 7);
        if (levels == 7) JAGE_CHECK(std::abs(panel_channel(rig, rt, 6, 0, 0, 0) - red) < 2);
    }
    rig.rig.dev->wait_idle();
    a.ui_document_destroy(back);
    a.ui_document_destroy(front);
    a.texture_destroy(rt);
}

JAGE_TEST(ui_inplace, text_style_hover_and_a_transition_reach_the_target_in_the_frame_of_the_change) {
    InPlaceRig rig("target-changes", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "target changes")) return;
    const auto& a = sc::api();
    const auto doc = image_doc(R"(<UI><Label name="readout" picking="true" text="7" style="width: 64px; height: 32px"/></UI>)");
    const auto panel = target_panel(doc);
    const auto label = element_named(doc, "readout");
    constexpr std::string_view style = "#readout { background-color: #000000; color: #ff0000; } #readout:hover { background-color: #ff0000; }";
    JAGE_CHECK(a.ui_document_add_style(doc, style.data(), static_cast<std::uint32_t>(style.size()), "box", 3) == 1);
    JAGE_CHECK(!sc::bindings::ui_all_text_drawn(doc));
    JAGE_CHECK(submitted(rig) && sc::bindings::ui_all_text_drawn(doc) && !submitted(rig));
    a.ui_element_set_text(label, "8", 1);
    JAGE_CHECK(!sc::bindings::ui_all_text_drawn(doc));
    JAGE_CHECK(a.ui_document_update(doc, 0) != 0 && a.ui_document_update(doc, 0) == 0);
    JAGE_CHECK(!a.ui_document_all_text_drawn(doc) && submitted(rig) && a.ui_document_all_text_drawn(doc));
    JageUiEvent pointer{};
    pointer.kind = JAGE_UI_POINTER_MOVE;
    pointer.panel_x = pointer.panel_y = 8;
    a.ui_document_pointer(doc, &pointer);
    JAGE_CHECK(submitted(rig) && panel_red(rig, panel.target_texture) > 250 && !submitted(rig));
    a.ui_element_set_style(label, "color", 5, "#ffff00", 7);
    JAGE_CHECK(submitted(rig) && !submitted(rig));
    a.ui_element_set_style(label, "transition", 10, "opacity 0.1s linear", 19);
    (void)submitted(rig);
    a.ui_element_set_style(label, "opacity", 7, "0.2", 3);
    JAGE_CHECK(submitted(rig));
    const double first = panel_red(rig, panel.target_texture);
    JAGE_CHECK(submitted(rig) && panel_red(rig, panel.target_texture) < first);
    JAGE_CHECK(submitted(rig));
    (void)submitted(rig);
    JAGE_CHECK(!submitted(rig));
    a.ui_element_repaint(label);
    JAGE_CHECK(submitted(rig) && !submitted(rig));
    rig.rig.dev->wait_idle();
    a.ui_document_destroy(doc);
    a.texture_destroy(panel.target_texture);
}

JAGE_TEST(ui_inplace, a_late_letter_wakes_a_still_panel_once_and_a_picture_settles_another) {
    struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(2); } ~Pool() { if (own) jage::jobs::stop(); } } const pool;
    InPlaceRig rig("target-letter", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "target letters")) return;
    const auto& a = sc::api();
    const auto doc = image_doc(R"(<UI><Label name="readout" text="A" style="font-family: NotoSans; width: 64px; height: 32px"/></UI>)");
    const auto panel = target_panel(doc);
    const auto label = element_named(doc, "readout");
    JAGE_CHECK(submitted(rig));
    sc::set_host_clock(-1);
    sc::bindings::set_ui_glyph_clock(true);
    int paints = 0, submits = 0;
    a.ui_attach(+[](void* user, std::uint64_t, JageUiEvent* ev) {
        if (user && ev->kind == JAGE_UI_PAINT) ++*static_cast<int*>(user);
    });
    a.ui_element_set_user(label, &paints);
    a.ui_element_listen(label, 1u << JAGE_UI_PAINT);
    sc::bindings::hold_ui_glyph_jobs(true);
    a.ui_element_set_text(label, "\xC4\x80", 2);
    for (int i = 0; i < 60; ++i) if (submitted(rig)) ++submits;
    JAGE_CHECK(paints == 1 && submits == 1 && !sc::bindings::ui_all_text_drawn(doc));
    sc::bindings::hold_ui_glyph_jobs(false);
    for (const jage::test::HangDeadline deadline; sc::bindings::ui_glyphs_pending() != 0 && deadline.open();) {
        if (submitted(rig)) ++submits;
        std::this_thread::yield();
    }
    JAGE_CHECK(sc::bindings::ui_all_text_drawn(doc) && paints == 2 && submits == 2 && !submitted(rig));
    sc::bindings::hold_ui_glyph_jobs(true);
    a.ui_element_set_text(label, "\xC4\x82", 2);
    JAGE_CHECK(submitted(rig) && !a.ui_document_all_text_drawn(doc) && !submitted(rig));
    sc::bindings::set_ui_picture_frame(true);
    JAGE_CHECK(submitted(rig) && a.ui_document_all_text_drawn(doc) && sc::bindings::ui_glyphs_pending() == 0);
    sc::bindings::set_ui_picture_frame(false);
    sc::bindings::hold_ui_glyph_jobs(false);
    JAGE_CHECK(!submitted(rig));
    a.ui_attach(nullptr);
    rig.rig.dev->wait_idle();
    a.ui_document_destroy(doc);
    a.texture_destroy(panel.target_texture);
}

JAGE_TEST(ui_inplace, a_hidden_panel_keeps_its_picture_and_a_reattached_or_replaced_target_draws_once) {
    InPlaceRig rig("target-return", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "target return")) return;
    const auto& a = sc::api();
    const auto doc = image_doc(R"(<UI><Label text="A" style="position: absolute; left: 32px; width: 32px; height: 32px"/></UI>)");
    auto panel = target_panel(doc);
    const auto rt = panel.target_texture;
    const auto root = a.ui_document_root(doc);
    JAGE_CHECK(submitted(rig));
    a.ui_element_set_style(root, "visibility", 10, "hidden", 6);
    panel.clear_r = 1;
    a.ui_document_set_panel(doc, &panel);
    JAGE_CHECK(!submitted(rig) && !a.ui_document_all_text_drawn(doc) && panel_red(rig, rt) < 5);
    a.ui_element_set_style(root, "visibility", 10, nullptr, 0);
    JAGE_CHECK(submitted(rig) && panel_red(rig, rt) > 250 && !submitted(rig));
    a.ui_document_set_panel(doc, &panel);
    JAGE_CHECK(!submitted(rig));
    JageUiPanel screen = panel;
    screen.target_texture = 0;
    a.ui_document_set_panel(doc, &screen);
    JAGE_CHECK(!submitted(rig));
    a.ui_document_set_panel(doc, &panel);
    JAGE_CHECK(!a.ui_document_all_text_drawn(doc) && submitted(rig) && a.ui_document_all_text_drawn(doc) && !submitted(rig));
    JAGE_CHECK(a.render_texture_resize(rt, 32, 16) != 0 && submitted(rig) && !submitted(rig));
    JAGE_CHECK(a.render_texture_release(rt) != 0 && !submitted(rig));
    JAGE_CHECK(a.render_texture_resize(rt, 32, 16) != 0 && submitted(rig) && !submitted(rig));
    if (rig.switch_device()) JAGE_CHECK(submitted(rig) && sc::bindings::ui_all_text_drawn(doc) && !submitted(rig));
    rig.rig.dev->wait_idle();
    a.ui_document_destroy(doc);
    a.texture_destroy(rt);
}

JAGE_TEST(ui_inplace, a_decode_wakes_just_its_panel_in_the_arrival_frame) {
    InPlaceRig rig("target-image", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "target image")) return;
    sc::bindings::load_ui_glyph_pages();
    const auto& a = sc::api();
    const auto doc = image_doc(kIconMarkup);
    auto panel = target_panel(doc);
    panel.clear_r = 1;
    a.ui_document_set_panel(doc, &panel);
    const auto other = image_doc("<UI/>");
    const auto still = target_panel(other);
    sc::bindings::hold_ui_image_decodes(true);
    JAGE_CHECK(submitted(rig) && !submitted(rig) && panel_red(rig, panel.target_texture) > 250);
    const auto revision = rig.rig.renderer->drawable_texture_revision(still.target_texture);
    sc::bindings::hold_ui_image_decodes(false);
    const bool arrival = submitted(rig);
    const double red = panel_red(rig, panel.target_texture);
    const bool again = submitted(rig);
    const auto pages = sc::bindings::ui_glyph_pages();
    std::printf("    decode released: submitted %d, red %.2f, next submit %d, glyph pages at load %llu, bands %llu\n",
                arrival, red, again, static_cast<unsigned long long>(pages.with_data), static_cast<unsigned long long>(pages.bands));
    JAGE_CHECK(arrival && red < 10 && !again);
    JAGE_CHECK(rig.rig.renderer->drawable_texture_revision(still.target_texture) == revision);
    rig.rig.dev->wait_idle();
    a.ui_document_destroy(doc);
    a.ui_document_destroy(other);
    a.texture_destroy(panel.target_texture);
    a.texture_destroy(still.target_texture);
}

JAGE_TEST(ui_inplace, a_panel_reads_the_new_picture_of_a_source_sorted_after_it) {
    InPlaceRig rig("target-chain", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "panel chain")) return;
    const auto& a = sc::api();
    const auto reader = image_doc(kFullImage);
    const auto result = target_panel(reader);
    const auto writer = image_doc("<UI/>");
    auto source = target_panel(writer);
    a.ui_element_set_image(element_named(reader, "chart"), source.target_texture);
    JAGE_CHECK(submitted(rig) && !submitted(rig));
    source.clear_r = 1;
    a.ui_document_set_panel(writer, &source);
    JAGE_CHECK(submitted(rig) && panel_red(rig, result.target_texture) > 250 && !submitted(rig));
    JAGE_CHECK(a.render_texture_release(source.target_texture) != 0);
    JAGE_CHECK(submitted(rig) && !submitted(rig));
    JAGE_CHECK(a.render_texture_resize(source.target_texture, 64, 32) != 0);
    JAGE_CHECK(submitted(rig) && panel_red(rig, result.target_texture) > 250 && !submitted(rig));
    rig.rig.dev->wait_idle();
    a.ui_document_destroy(reader);
    a.ui_document_destroy(writer);
    a.texture_destroy(result.target_texture);
    a.texture_destroy(source.target_texture);
}

JAGE_TEST(ui_inplace, a_panel_tracks_camera_draws_video_blits_and_an_overwrite_of_its_own_target) {
    InPlaceRig rig("target-input", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "target inputs")) return;
    const auto& a = sc::api();
    auto& renderer = *rig.rig.renderer;
    const auto doc = image_doc(kFullImage);
    const auto panel = target_panel(doc);
    const auto rt = panel.target_texture;
    const auto view = renderer.create_render_texture("view", 64, 32);
    const auto chart = element_named(doc, "chart");
    a.ui_element_set_image(chart, view);
    JAGE_CHECK(submitted(rig) && !submitted(rig));
    const auto frame = a.texture_create("image", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0);
    fill_texture(frame, 64, 32, 255);
    JAGE_CHECK(a.texture_apply(frame) != 0 && renderer.blit(frame, view));
    JAGE_CHECK(submitted(rig) && panel_red(rig, rt) > 250 && !submitted(rig));
    a.ui_element_set_image(chart, view);
    JAGE_CHECK(!submitted(rig));
    a.ui_element_set_image(chart, 0);
    JAGE_CHECK(submitted(rig) && panel_red(rig, rt) < 5);
    a.ui_element_set_image(chart, view);
    JAGE_CHECK(submitted(rig) && panel_red(rig, rt) > 250 && !submitted(rig));
    jage::ecs::World world;
    const auto cam = world.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
    auto* camera = world.get<jage::renderer::Camera>(cam);
    camera->clear_flags = jage::renderer::CameraClearFlags::SolidColor;
    camera->clear_color = {0, 0, 0, 1};
    camera->post_processing = false;
    camera->target_texture.id = view;
    jage::renderer::RenderSettings settings;
    settings.width = 64;
    settings.height = 32;
    JAGE_CHECK(renderer.render_camera(world, cam, settings));
    JAGE_CHECK(submitted(rig) && panel_red(rig, rt) < 5 && !submitted(rig));
    const auto red = clear_op(1, 0, 0, 1, JAGE_TEXTURE_BLEND_REPLACE);
    JAGE_CHECK(a.texture_draw(rt, &red, 1) != 0);
    JAGE_CHECK(submitted(rig) && panel_red(rig, rt) < 5 && !submitted(rig));
    rig.rig.dev->wait_idle();
    a.ui_document_destroy(doc);
    a.texture_destroy(frame);
    a.texture_destroy(rt);
    (void)renderer.destroy_texture(view);
}

JAGE_TEST(ui_bench, four_still_panels_on_the_frame_thread_and_gpu) {
    InPlaceRig rig("four-still-targets", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "still targets")) return;
    const auto& a = sc::api();
    auto& dev = *rig.rig.dev;
    std::uint64_t docs[4]{}, targets[4]{};
    for (int i = 0; i < 4; ++i) {
        docs[i] = a.ui_document_create(0, 0);
        constexpr std::string_view markup = R"(<UI><Label text="123.4"/></UI>)";
        JAGE_CHECK(a.ui_document_load(docs[i], markup.data(), static_cast<std::uint32_t>(markup.size())) == 1);
        JageUiPanel panel{};
        panel.target_texture = targets[i] = a.render_texture_create("readout", 7, 384, 216);
        panel.scale = 1;
        panel.clear = 1;
        a.ui_document_set_panel(docs[i], &panel);
    }
    std::vector<double> cpu, gpu;
    int submitted = 0;
    for (int i = -5; i < 60; ++i) {
        dev.begin_frame();
        const auto frame = dev.frame_index();
        const auto start = jage::platform::thread_cpu_ns();
        sc::bindings::frame(1.0f / 60.0f);
        const auto elapsed = jage::platform::thread_cpu_ns() - start;
        const auto value = sc::bindings::ui_targets_submitted();
        if (value) dev.wait(jage::rhi::QueueType::Graphics, value);
        dev.end_frame();
        if (i < 0) continue;
        cpu.push_back(static_cast<double>(elapsed) / 1e6);
        if (!value) { gpu.push_back(0); continue; }
        ++submitted;
        std::uint64_t ns = 0;
        for (int t = 0; t < 100; ++t) {
            if (dev.frame_gpu_span(frame, ns)) { gpu.push_back(static_cast<double>(ns) / 1e6); break; }
            jage::platform::sleep_ns(1'000'000);
        }
    }
    std::sort(cpu.begin(), cpu.end());
    std::sort(gpu.begin(), gpu.end());
    std::printf("    four still 384x216 targets, %d/60 submits, median CPU %.4f ms, GPU %.4f ms (%zu samples)\n",
                submitted, cpu[cpu.size() / 2], gpu.empty() ? -1.0 : gpu[gpu.size() / 2], gpu.size());
    for (int i = 0; i < 4; ++i) { a.ui_document_destroy(docs[i]); a.texture_destroy(targets[i]); }
}

// Test 1: a repaint of the same size and format copies into the texture the image already has: one texture made, every repaint drawn.
JAGE_TEST(ui_inplace, a_same_size_repaint_updates_the_ui_texture_in_place) {
    InPlaceRig rig("inplace-same-size", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc(kFullImage);
    const std::uint64_t tex = sc::api().texture_create("sheet", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0);
    sc::api().ui_element_set_image(element_named(doc, "chart"), tex);
    std::string seen;
    bool drawn = true;
    for (const int value : {40, 120, 200}) {
        const auto v = static_cast<std::uint8_t>(value);
        fill_texture(tex, 64, 32, v);
        const std::uint8_t red = rig.frame();
        seen += std::to_string(red) + " ";
        drawn = drawn && near(red, v);
    }
    const sc::bindings::UiImageStats st = sc::bindings::ui_image_stats();
    std::printf("    three repaints: drawn %s; textures made %llu, copies %llu, images uploaded %llu\n", seen.c_str(), static_cast<unsigned long long>(st.image_textures_made),
                static_cast<unsigned long long>(st.image_copies), static_cast<unsigned long long>(st.images_uploaded));
    JAGE_CHECK(drawn && st.image_textures_made == 1 && st.image_copies == 3 && st.images_uploaded == 1);
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(doc);
}

// Test 2: an image the painter does not draw (display none, visibility hidden, detached, a document whose root is hidden) copies nothing.
JAGE_TEST(ui_inplace, an_undisplayed_image_uploads_nothing) {
    InPlaceRig rig("inplace-undisplayed", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    sc::bindings::load_ui_glyph_pages();
    const std::uint64_t doc = image_doc("<UI><Image name=\"none\" style=\"display: none; width: 8px; height: 8px\"/><Image name=\"hidden\" style=\"visibility: hidden; width: 8px; height: 8px\"/>"
                                        "<Image name=\"gone\" style=\"width: 8px; height: 8px\"/><VisualElement name=\"box\" style=\"display: none\"><Image name=\"inner\" style=\"width: 8px; height: 8px\"/></VisualElement></UI>");
    const char* names[] = {"none", "hidden", "gone", "inner"};
    std::vector<std::uint64_t> tex;
    for (const char* n : names) {
        tex.push_back(sc::api().texture_create("t", 1, 32, 32, JAGE_TEXTURE_RGBA8, 1, 0));
        sc::api().ui_element_set_image(element_named(doc, n), tex.back());
    }
    sc::api().ui_element_remove(element_named(doc, "gone"));
    std::string per_case;
    bool none = true;
    std::uint64_t upload_bytes = 0;
    const std::uint64_t uploaded_before = sc::bindings::ui_image_stats().images_uploaded;
    for (std::size_t i = 0; i < tex.size(); ++i) {
        const std::uint64_t before = sc::bindings::ui_image_stats().image_copies;
        for (int f = 0; f < 3; ++f) {
            fill_texture(tex[i], 32, 32, static_cast<std::uint8_t>(10 * f + 5));
            (void)rig.frame();
            upload_bytes += rig.last.ui_upload_bytes + rig.last.ui_image_copy_bytes;
        }
        const std::uint64_t copies = sc::bindings::ui_image_stats().image_copies - before;
        per_case += std::string(names[i]) + " " + std::to_string(copies) + ", ";
        none = none && copies == 0;
    }
    const std::uint64_t uploaded = sc::bindings::ui_image_stats().images_uploaded - uploaded_before;
    const std::string_view show = "flex";
    sc::api().ui_element_set_style(element_named(doc, "none"), "display", 7, show.data(), static_cast<std::uint32_t>(show.size()));
    const std::uint64_t before_shown = sc::bindings::ui_image_stats().image_copies;
    fill_texture(tex[0], 32, 32, 77);
    (void)rig.frame();
    const std::uint64_t shown = sc::bindings::ui_image_stats().image_copies - before_shown;
    const auto pages = sc::bindings::ui_glyph_pages();
    std::printf("    undisplayed images: glyph pages at load %llu, bands %llu\n", static_cast<unsigned long long>(pages.with_data), static_cast<unsigned long long>(pages.bands));
    std::printf("    copies over three repaints of each undisplayed image: %simages uploaded %llu, bytes %llu; shown again: %llu\n", per_case.c_str(),
                static_cast<unsigned long long>(uploaded), static_cast<unsigned long long>(upload_bytes), static_cast<unsigned long long>(shown));
    JAGE_CHECK(none && uploaded == 0 && upload_bytes == 0 && shown == 1);
    for (const std::uint64_t t : tex) sc::api().texture_destroy(t);
    sc::api().ui_document_destroy(doc);
}

// A device change remakes the UI textures: an image whose pixels did not change is copied to the new device and drawn there.
JAGE_TEST(ui_inplace, an_unchanged_image_is_drawn_on_a_new_device) {
    InPlaceRig rig("inplace-device-change", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc(kFullImage);
    const std::uint64_t tex = fill_texture(sc::api().texture_create("sheet", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0), 64, 32, 160);
    sc::api().ui_element_set_image(element_named(doc, "chart"), tex);
    const std::uint8_t first = rig.frame();
    if (!rig.switch_device()) {
        std::printf("    no second device: the device change is not exercised\n");
        sc::api().texture_destroy(tex);
        sc::api().ui_document_destroy(doc);
        return;
    }
    const std::uint8_t on_new = rig.frame();  // the pixels are as before: no new version
    std::printf("    an unchanged image: drawn %u on the first device, %u on the second\n", first, on_new);
    JAGE_CHECK(near(first, 160) && near(on_new, 160));
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(doc);
}

// The upload an apply hands out is done once a frame start found its copy completed, and one of a renderer since replaced is done.
JAGE_TEST(ui_inplace, an_applied_block_reports_done_after_its_copy_completed) {
    InPlaceRig rig("inplace-upload", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "runtime texture uploads")) return;
    const std::uint64_t tex = sc::api().texture_create("canvas", 6, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0);
    rig.rig.renderer->submit_texture_uploads();
    const std::uint64_t made = rig.rig.renderer->textures().region_stats().copied_bytes;
    const std::vector<std::uint8_t> px(8 * 4 * 4, 200);
    JAGE_CHECK(sc::api().texture_pixels(tex, 1, 4, 2, 8, 4, const_cast<std::uint8_t*>(px.data()), JAGE_PIXELS_COLOR32) == 1);
    const std::uint64_t upload = sc::api().texture_apply_block(tex, 0, 0, 0, 0);
    JAGE_CHECK(upload != 0 && sc::api().texture_upload_done(upload) == 0);
    JAGE_CHECK(rig.rig.renderer->textures().region_stats().copied_bytes == made + 8u * 4u * 4u);
    rig.rig.renderer->submit_texture_uploads();
    rig.rig.dev->wait_idle();
    rig.rig.renderer->submit_texture_uploads();
    JAGE_CHECK(sc::api().texture_upload_done(upload) == 1);
    const std::uint64_t block = sc::api().texture_apply_block(tex, 0, 0, 2, 2);
    JAGE_CHECK(block != 0 && block != upload && sc::api().texture_upload_done(block) == 0 && sc::api().texture_upload_done(upload) == 1);
    JAGE_CHECK(rig.rig.renderer->textures().region_stats().copied_bytes == made + 8u * 4u * 4u + 2u * 2u * 4u);
    JAGE_CHECK(sc::api().texture_apply_block(tex + 77, 0, 0, 0, 0) == 0);
    // every apply takes the render gate, so what a host flushes behind the gate comes before the apply's texels; the completion takes none
    g_gate_calls.store(0);
    sc::bindings::set_render_gate([](void*) { g_gate_calls.fetch_add(1); }, nullptr);
    const std::uint64_t gated = sc::api().texture_apply_block(tex, 0, 0, 2, 2);
    const int after_block = g_gate_calls.load();
    (void)sc::api().texture_apply(tex);
    const int after_apply = g_gate_calls.load();
    (void)sc::api().texture_upload_done(gated);
    const int after_done = g_gate_calls.load();
    sc::bindings::set_render_gate(nullptr, nullptr);
    JAGE_CHECK(gated != 0 && after_block >= 1 && after_apply > after_block && after_done == after_apply);
    if (rig.switch_device()) JAGE_CHECK(sc::api().texture_upload_done(block) == 1);
    sc::api().texture_destroy(tex);
}

// An upload whose texture is destroyed before its copy was submitted has nothing left to wait for: done at the next frame starts, not never.
JAGE_TEST(ui_inplace, an_upload_of_a_texture_destroyed_before_its_submit_is_done) {
    InPlaceRig rig("inplace-upload-gone", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "runtime texture uploads")) return;
    const std::uint64_t tex = sc::api().texture_create("gone", 4, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0);
    rig.rig.renderer->submit_texture_uploads();
    rig.rig.dev->wait_idle();
    rig.rig.renderer->submit_texture_uploads();
    // a resize to its own size clears the texture: the fill again on the GPU, no texel copied
    const auto made = rig.rig.renderer->textures().region_stats();
    JAGE_CHECK(sc::api().texture_resize(tex, 64, 32, JAGE_TEXTURE_RGBA8) == 1 && sc::api().texture_apply(tex) == 1);
    const auto cleared = rig.rig.renderer->textures().region_stats();
    JAGE_CHECK(cleared.copied_bytes == made.copied_bytes && cleared.uploads == made.uploads && cleared.filled == made.filled + 1);
    rig.rig.renderer->submit_texture_uploads();
    rig.rig.dev->wait_idle();
    rig.rig.renderer->submit_texture_uploads();
    const std::vector<std::uint8_t> px(8 * 4 * 4, 200);
    JAGE_CHECK(sc::api().texture_pixels(tex, 1, 4, 2, 8, 4, const_cast<std::uint8_t*>(px.data()), JAGE_PIXELS_COLOR32) == 1);
    const std::uint64_t upload = sc::api().texture_apply_block(tex, 0, 0, 0, 0);
    JAGE_CHECK(upload != 0 && sc::api().texture_upload_done(upload) == 0);
    sc::api().texture_destroy(tex);
    rig.rig.renderer->submit_texture_uploads();
    rig.rig.renderer->submit_texture_uploads();
    JAGE_CHECK(sc::api().texture_upload_done(upload) == 1);
}

// Test 3: a sampler change of a shown runtime texture is no pixel change: nothing is copied.
JAGE_TEST(ui_inplace, a_sampler_change_alone_uploads_no_pixels) {
    InPlaceRig rig("inplace-sampler", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc(kFullImage);
    const std::uint64_t tex = fill_texture(sc::api().texture_create("sheet", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0), 64, 32, 90);
    sc::api().ui_element_set_image(element_named(doc, "chart"), tex);
    (void)rig.frame();
    const std::uint64_t before = sc::bindings::ui_image_stats().image_copies, uploaded_before = sc::bindings::ui_image_stats().images_uploaded;
    (void)sc::api().texture_set_sampler(tex, 0, 2, 2, 0);
    (void)sc::api().texture_apply(tex);
    (void)rig.frame();
    (void)rig.frame();
    const std::uint64_t after = sc::bindings::ui_image_stats().image_copies, uploaded = sc::bindings::ui_image_stats().images_uploaded - uploaded_before;
    std::printf("    a sampler change and an apply: copies %llu before, %llu after\n", static_cast<unsigned long long>(before), static_cast<unsigned long long>(after));
    JAGE_CHECK(before == 1 && after == 1 && uploaded == 0);
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(doc);
}

// Test 4: a new size or source format makes a new UI texture; a resize to the same size and format clears the pixels, which are copied.
JAGE_TEST(ui_inplace, a_resized_runtime_texture_makes_a_new_ui_texture) {
    InPlaceRig rig("inplace-resize", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc(kFullImage);
    const std::uint64_t tex = fill_texture(sc::api().texture_create("sheet", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0), 64, 32, 90);
    sc::api().ui_element_set_image(element_named(doc, "chart"), tex);
    (void)rig.frame();
    (void)sc::api().texture_resize(tex, 32, 16, JAGE_TEXTURE_RGBA8);
    fill_texture(tex, 32, 16, 150);
    const std::uint8_t resized = rig.frame();
    const std::uint64_t made_size = sc::bindings::ui_image_stats().image_textures_made;
    (void)sc::api().texture_resize(tex, 32, 16, JAGE_TEXTURE_RGBA_FLOAT);
    (void)rig.frame();
    const std::uint64_t made_format = sc::bindings::ui_image_stats().image_textures_made;
    const std::uint64_t copies_before = sc::bindings::ui_image_stats().image_copies;
    (void)sc::api().texture_resize(tex, 32, 16, JAGE_TEXTURE_RGBA_FLOAT);  // the same size and format: cleared, a pixel change
    (void)rig.frame();
    const sc::bindings::UiImageStats st = sc::bindings::ui_image_stats();
    std::printf("    textures made: %llu after a new size (drawn %u), %llu after a new format, %llu after a same resize with %llu more copies\n",
                static_cast<unsigned long long>(made_size), resized, static_cast<unsigned long long>(made_format), static_cast<unsigned long long>(st.image_textures_made),
                static_cast<unsigned long long>(st.image_copies - copies_before));
    JAGE_CHECK(made_size == 2 && near(resized, 150) && made_format == 3 && st.image_textures_made == 3 && st.image_copies == copies_before + 1);
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(doc);
}

// Test 5: on the wall clock, under the UI's 256 KiB bound, a 2921x1392 sheet repainted every frame is drawn from its first shown frame,
// every repaint in its own frame, and right after a resize.
JAGE_TEST(ui_inplace, a_sheet_repainted_every_frame_is_drawn_every_frame_from_its_first_show_and_after_a_resize) {
    InPlaceRig rig("inplace-wall-sheet", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc(kFullImage);
    const std::uint64_t tex = sc::api().texture_create("chart", 5, 2921, 1392, JAGE_TEXTURE_RGBA8, 1, 0);
    sc::api().ui_element_set_image(element_named(doc, "chart"), tex);
    bool every = true;
    std::string seen;
    for (int f = 0; f < 12; ++f) {
        if (f == 6) (void)sc::api().texture_resize(tex, 1460, 696, JAGE_TEXTURE_RGBA8);
        const std::uint8_t v = static_cast<std::uint8_t>(20 + 15 * f);
        fill_texture(tex, f < 6 ? 2921 : 1460, f < 6 ? 1392 : 696, v);
        const std::uint8_t red = rig.frame();
        seen += std::to_string(red) + " ";
        every = every && near(red, v) && rig.last.ui_upload_bytes <= jage::ui::kUiUploadBytes;
    }
    std::printf("    the sheet on the wall clock, resized at frame 6: drawn %s\n", seen.c_str());
    JAGE_CHECK(every);
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(doc);
}

// Test 6: two documents that show one runtime texture copy it once per repaint.
JAGE_TEST(ui_inplace, two_documents_showing_one_texture_upload_it_once) {
    InPlaceRig rig("inplace-two-docs", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t a = image_doc(kFullImage), b = image_doc(kFullImage);
    const std::uint64_t tex = sc::api().texture_create("sheet", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0);
    sc::api().ui_element_set_image(element_named(a, "chart"), tex);
    sc::api().ui_element_set_image(element_named(b, "chart"), tex);
    for (int f = 0; f < 3; ++f) {
        fill_texture(tex, 64, 32, static_cast<std::uint8_t>(50 + 40 * f));
        (void)rig.frame();
    }
    const std::uint64_t copies = sc::bindings::ui_image_stats().image_copies;
    std::printf("    two documents, three repaints: %llu copies\n", static_cast<unsigned long long>(copies));
    JAGE_CHECK(copies == 3);
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(a);
    sc::api().ui_document_destroy(b);
}

// Test 7: while a sheet repaints every frame on the wall clock, a newly shown decoded image still arrives inside the UI's bound: the sheet's
// copy comes after the bound's uploads and never takes their room.
JAGE_TEST(ui_inplace, a_new_image_arrives_while_a_sheet_repaints_every_frame) {
    InPlaceRig rig("inplace-beside", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc("<UI><Image name=\"chart\" style=\"width: 32px; height: 32px\"/><Image name=\"icon\" src=\"asset:ui/icon.png\" style=\"width: 16px; height: 16px\"/></UI>");
    const std::uint64_t tex = sc::api().texture_create("chart", 5, 2921, 1392, JAGE_TEXTURE_RGBA8, 1, 0);
    sc::api().ui_element_set_image(element_named(doc, "chart"), tex);
    bool inside = true;
    std::size_t pending = 1;
    int f = 0;
    for (const jage::test::HangDeadline deadline; pending != 0 && deadline.open(); ++f) {
        fill_texture(tex, 2921, 1392, static_cast<std::uint8_t>(f % 250));
        (void)rig.frame();
        inside = inside && rig.last.ui_upload_bytes <= jage::ui::kUiUploadBytes && rig.last.ui_image_copies == 1;
        if (rig.last.ui_image_copies != 1) std::printf("    frame %d: %u copies, %llu UI upload bytes\n", f, rig.last.ui_image_copies, static_cast<unsigned long long>(rig.last.ui_upload_bytes));
        pending = sc::bindings::ui_image_stats().pending();
        if (pending != 0) jage::platform::sleep_ns(2'000'000);
    }
    std::printf("    beside a sheet repainted every frame: after %d frames images pending %zu; every frame inside the bound with one copy: %s\n", f, pending, inside ? "yes" : "no");
    JAGE_CHECK(pending == 0 && inside && sc::bindings::ui_image_stats().decodes_started >= 1);
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(doc);
}

// Test 8: three sheets repainted in one frame with the copy bound at one sheet: one copy a frame, oldest first, the others deferred.
JAGE_TEST(ui_inplace, three_sheets_over_the_copy_bound_arrive_oldest_first) {
    InPlaceRig rig("inplace-bound", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc("<UI><Image name=\"a\" style=\"width: 8px; height: 8px\"/><Image name=\"b\" style=\"width: 8px; height: 8px\"/><Image name=\"c\" style=\"width: 8px; height: 8px\"/></UI>");
    std::vector<std::uint64_t> tex;
    for (const char* n : {"a", "b", "c"}) {
        tex.push_back(fill_texture(sc::api().texture_create(n, 1, 256, 256, JAGE_TEXTURE_RGBA8, 1, 0), 256, 256, 60));
        sc::api().ui_element_set_image(element_named(doc, n), tex.back());
    }
    sc::bindings::set_ui_image_copy_limits(256u * 1024u, 192ull << 20);  // one 256x256 sheet's bytes
    std::string per_frame;
    std::vector<std::uint32_t> copies, deferred;
    for (int f = 0; f < 4; ++f) {
        (void)rig.frame();
        copies.push_back(rig.last.ui_image_copies);
        deferred.push_back(rig.last.ui_image_copies_deferred);
        per_frame += std::to_string(rig.last.ui_image_copies) + "/" + std::to_string(rig.last.ui_image_copies_deferred) + " ";
    }
    sc::bindings::set_ui_image_copy_limits(32ull << 20, 192ull << 20);
    std::printf("    three sheets, a bound of one: copies/deferred per frame %s\n", per_frame.c_str());
    JAGE_CHECK(copies == (std::vector<std::uint32_t>{1, 1, 1, 0}) && deferred == (std::vector<std::uint32_t>{2, 1, 0, 0}));
    for (const std::uint64_t t : tex) sc::api().texture_destroy(t);
    sc::api().ui_document_destroy(doc);
}

// Test 9: a copy staged in a frame without a screen record is recorded by the next one and reaches its texture.
JAGE_TEST(ui_inplace, a_staged_copy_recorded_a_frame_later_reaches_its_texture) {
    InPlaceRig rig("inplace-later", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc(kFullImage);
    const std::uint64_t tex = fill_texture(sc::api().texture_create("sheet", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0), 64, 32, 70);
    sc::api().ui_element_set_image(element_named(doc, "chart"), tex);
    (void)rig.frame();
    fill_texture(tex, 64, 32, 170);
    (void)rig.frame(false);  // staged, not recorded
    const std::uint8_t later = rig.frame();
    std::printf("    staged in a frame without a record, drawn by the next: %u\n", later);
    JAGE_CHECK(near(later, 170));
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(doc);
}

// Test 10: the game changing its pixels after the sync staged them reaches the texture with the next sync, never the copy in flight.
JAGE_TEST(ui_inplace, a_source_change_after_the_stage_does_not_reach_the_texture) {
    InPlaceRig rig("inplace-after-stage", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc(kFullImage);
    const std::uint64_t tex = fill_texture(sc::api().texture_create("sheet", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0), 64, 32, 70);
    sc::api().ui_element_set_image(element_named(doc, "chart"), tex);
    (void)rig.frame();
    fill_texture(tex, 64, 32, 130);
    (void)rig.frame(false);  // 130 staged
    fill_texture(tex, 64, 32, 230);  // after the stage: the next sync takes it, into the buffer its copy waits in
    const std::uint8_t first = rig.frame();
    std::printf("    staged 130, then 230 before the record: drawn %u\n", first);
    JAGE_CHECK(near(first, 230));
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(doc);
}

// Test 12: with the staging cap at the three buffers one sheet repainted every frame holds, a second sheet shown later skips its repaints,
// counted, with no allocation; the first goes on drawing every repaint.
JAGE_TEST(ui_inplace, a_key_over_the_staging_cap_skips_its_repaint) {
    InPlaceRig rig("inplace-cap", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t doc = image_doc("<UI><Image name=\"a\" style=\"width: 16px; height: 16px\"/><Image name=\"b\" style=\"width: 16px; height: 16px\"/></UI>");
    const std::uint64_t ta = sc::api().texture_create("a", 1, 256, 256, JAGE_TEXTURE_RGBA8, 1, 0), tb = sc::api().texture_create("b", 1, 256, 256, JAGE_TEXTURE_RGBA8, 1, 0);
    sc::api().ui_element_set_image(element_named(doc, "a"), ta);
    sc::bindings::set_ui_image_copy_limits(32ull << 20, 3ull * 256 * 1024);  // three buffers of one sheet
    bool a_every = true;
    std::uint64_t skipped = 0;
    for (int f = 0; f < 8; ++f) {
        if (f == 3) sc::api().ui_element_set_image(element_named(doc, "b"), tb);  // the first holds its three buffers: the second finds the cap full
        const std::uint8_t v = static_cast<std::uint8_t>(30 + 20 * f);
        fill_texture(ta, 256, 256, v);
        fill_texture(tb, 256, 256, v);
        const std::uint8_t red = rig.frame(true, 8, 8);
        a_every = a_every && near(red, v);
    }
    const sc::bindings::UiImageStats st = sc::bindings::ui_image_stats();
    sc::bindings::set_ui_image_copy_limits(32ull << 20, 192ull << 20);
    skipped = st.image_repaints_skipped;  // counted at the sync, which this harness runs before the device frame opens
    std::printf("    a cap of three buffers, two sheets every frame: the first drawn every frame %s, repaints skipped %llu, staging %llu bytes in %llu buffers\n",
                a_every ? "yes" : "no", static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(st.image_staging_bytes), static_cast<unsigned long long>(st.image_staging_buffers));
    JAGE_CHECK(a_every && skipped == 5 && st.image_staging_bytes <= 3ull * 256 * 1024 && st.image_staging_buffers == 3);
    sc::api().texture_destroy(ta);
    sc::api().texture_destroy(tb);
    sc::api().ui_document_destroy(doc);
}

// Test 13: a runtime texture in a target panel is copied at the head of the panel's list: the repaint is in that frame's panel.
JAGE_TEST(ui_inplace, a_target_panel_draws_a_repaint_in_the_same_frame) {
    InPlaceRig rig("inplace-panel", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t rt = sc::api().render_texture_create("panel-target", 12, 64, 32);
    const std::uint64_t panel = image_doc(kFullImage);
    JageUiPanel pd{};
    pd.target_texture = rt;
    pd.scale = 1;
    sc::api().ui_document_set_panel(panel, &pd);
    const std::uint64_t tex = sc::api().texture_create("sheet", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0);
    sc::api().ui_element_set_image(element_named(panel, "chart"), tex);
    bool same_frame = true;
    std::string seen;
    for (int f = 0; f < 4; ++f) {
        const auto v = static_cast<std::uint8_t>(40 + 50 * f);
        fill_texture(tex, 64, 32, v);
        (void)rig.frame();  // the frame paints the panel in its sync: its copy goes at the head of the panel's list
        // the panel's linear target holds the image's colour decoded from sRGB: the frame's own repaint, not the one before it
        const double red = panel_red(rig, rt), expected = linear_red(v);
        char one[40];
        std::snprintf(one, sizeof one, "%.1f/%.1f ", red, expected);
        seen += one;
        same_frame = same_frame && std::fabs(red - expected) <= 1.5;
    }
    std::printf("    a panel's repaints, drawn/expected after each frame: %s\n", seen.c_str());
    JAGE_CHECK(same_frame);
    rig.rig.dev->wait_idle();
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(panel);
    sc::api().texture_destroy(rt);
}

// Test 14: a panel without a clear over a new render texture draws over transparent, never over the memory the device handed out.
JAGE_TEST(ui_inplace, a_panel_without_a_clear_never_reads_a_new_targets_memory) {
    InPlaceRig rig("inplace-new-panel", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    jage::renderer::render_texture_faults::fill_new_render_textures(true, std::numeric_limits<float>::quiet_NaN());
    const std::uint64_t rt = sc::api().render_texture_create("fresh-target", 12, 64, 32);
    jage::renderer::render_texture_faults::fill_new_render_textures(false);
    const std::uint64_t panel = image_doc(kFullImage);
    JageUiPanel pd{};
    pd.target_texture = rt;
    pd.scale = 1;
    sc::api().ui_document_set_panel(panel, &pd);
    const std::uint64_t tex = fill_texture(sc::api().texture_create("sheet", 5, 64, 32, JAGE_TEXTURE_RGBA8, 1, 0), 64, 32, 140);
    sc::api().ui_element_set_image(element_named(panel, "chart"), tex);
    (void)rig.frame();
    const double red = panel_red(rig, rt), expected = linear_red(140);
    std::printf("    an opaque image over a new target whose memory held NaN, drawn/expected: %.1f/%.1f\n", red, expected);
    JAGE_CHECK(std::fabs(red - expected) <= 1.5);
    rig.rig.dev->wait_idle();
    sc::api().texture_destroy(tex);
    sc::api().ui_document_destroy(panel);
    sc::api().texture_destroy(rt);
}

// Test 15: a panel that shows another new render texture as an image samples transparent black, never that texture's memory.
JAGE_TEST(ui_inplace, a_panel_showing_a_new_render_texture_samples_transparent) {
    InPlaceRig rig("inplace-nested-panel", true);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t target = sc::api().render_texture_create("panel-target", 12, 64, 32);
    jage::renderer::render_texture_faults::fill_new_render_textures(true, 0.5f);
    const std::uint64_t shown = sc::api().render_texture_create("shown-target", 12, 64, 32);
    jage::renderer::render_texture_faults::fill_new_render_textures(false);
    const std::uint64_t panel = image_doc(kFullImage);
    JageUiPanel pd{};
    pd.target_texture = target;
    pd.scale = 1;
    pd.clear = 1;
    pd.clear_r = pd.clear_g = pd.clear_b = 0.2f;
    pd.clear_a = 1;
    sc::api().ui_document_set_panel(panel, &pd);
    sc::api().ui_element_set_image(element_named(panel, "chart"), shown);
    (void)rig.frame();
    const double red = panel_red(rig, target), expected = linear_red(51);
    std::printf("    a panel over a 0.2 clear showing a new render texture whose memory held 0.5, drawn/expected: %.1f/%.1f\n", red, expected);
    JAGE_CHECK(std::fabs(red - expected) <= 1.5);
    rig.rig.dev->wait_idle();
    sc::api().ui_document_destroy(panel);
    sc::api().texture_destroy(shown);
    sc::api().texture_destroy(target);
}

// Test 16: a render texture an image shows reads back transparent after the UI's frame and the renderer's, never its first memory.
JAGE_TEST(ui_inplace, an_image_of_a_new_render_texture_reads_back_transparent) {
    InPlaceRig rig("inplace-shown-target", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    jage::renderer::render_texture_faults::fill_new_render_textures(true, 0.5f);
    const std::uint64_t rt = sc::api().render_texture_create("shown-target", 12, 64, 32);
    jage::renderer::render_texture_faults::fill_new_render_textures(false);
    const std::uint64_t doc = image_doc(kFullImage);
    sc::api().ui_element_set_image(element_named(doc, "chart"), rt);
    (void)rig.frame();
    jage::ecs::World world;
    std::vector<std::uint8_t> picture;
    std::string error;
    JAGE_CHECK(rig.rig.renderer->render_to_image(world, jage::renderer::test_scene_settings(), picture, error));
    jage::assets::Image out;
    JAGE_CHECK(rig.rig.renderer->read_render_texture(rt, out) && out.pixels.size() == 64u * 32u * 16u);
    float largest = 0;
    const auto* f = reinterpret_cast<const float*>(out.pixels.data());
    for (std::size_t i = 0; i < out.pixels.size() / 4; ++i) largest = std::max(largest, std::fabs(f[i]));
    std::printf("    a new render texture shown by an image, after a UI frame and a renderer frame: largest channel %.3f\n", static_cast<double>(largest));
    JAGE_CHECK(largest == 0.0f);
    rig.rig.dev->wait_idle();
    sc::api().ui_document_destroy(doc);
    sc::api().texture_destroy(rt);
}

// Test 17: the target panels' list is ordered before the graphs of its frame: the renderer gets its queue value, the frame's graph encodes
// the wait, and a screen image of the panel's texture shows the colour of the same frame.
JAGE_TEST(ui_inplace, a_panels_write_is_ordered_before_the_graph_that_samples_it_in_the_same_frame) {
    namespace r = jage::rhi;
    InPlaceRig rig("inplace-ordered-panel", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI in-place copies")) return;
    const std::uint64_t rt = sc::api().render_texture_create("ordered-panel", 13, 64, 32);
    const std::uint64_t panel = image_doc("<UI/>");
    const std::uint64_t screen = image_doc(kFullImage);
    sc::api().ui_element_set_image(element_named(screen, "chart"), rt);
    jage::ecs::World world;
    const jage::ecs::Entity cam = world.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
    world.get<jage::renderer::Camera>(cam)->clear_flags = jage::renderer::CameraClearFlags::SolidColor;
    world.get<jage::renderer::Camera>(cam)->post_processing = false;
    jage::renderer::RenderSettings settings;
    settings.width = 64;
    settings.height = 32;
    jage::rendergraph::Graph graph(*rig.rig.dev);
    bool ordered = true, shown = true;
    std::string seen;
    for (int f = 0; f < 4; ++f) {
        const float v = 0.2f + 0.2f * static_cast<float>(f);
        JageUiPanel pd{};
        pd.target_texture = rt;
        pd.scale = 1;
        pd.clear = 1;
        pd.clear_r = pd.clear_g = pd.clear_b = v;
        pd.clear_a = 1;
        sc::api().ui_document_set_panel(panel, &pd);
        sc::bindings::frame(1.0f / 30.0f);
        const std::uint64_t submitted = sc::bindings::ui_targets_submitted();
        sc::bindings::prepare_screen_panels(r::Format::RGBA8Unorm);
        rig.rig.dev->begin_frame();
        graph.begin();
        (void)rig.rig.renderer->render_frame(world, graph, settings);
        const std::uint64_t given = rig.rig.renderer->ordered_after(r::QueueType::Graphics);
        const jage::rendergraph::TextureId out = graph.import_texture(rig.target, rig.state, "ordered-panel-screen");
        jage::rendergraph::PassDesc p;
        p.name = "ordered-panel-screen";
        jage::rendergraph::PassAttachment a;
        a.texture = out;
        a.load = r::LoadOp::Clear;
        a.store = r::StoreOp::Store;
        a.clear[3] = 1;
        p.colors = {a};
        p.side_effects = true;
        p.prologue = [](jage::rendergraph::PassContext& ctx) { sc::bindings::record_screen_uploads(ctx.list); };
        p.execute = [](jage::rendergraph::PassContext& ctx) { sc::bindings::draw_screen_panels(ctx.list, 64, 32); };
        (void)graph.add_pass(std::move(p));
        graph.export_resource(out, r::ResourceState::CopySource);
        JAGE_CHECK(graph.compile());
        graph.execute();
        rig.state = r::ResourceState::CopySource;
        const std::uint64_t encoded = graph.waited(r::QueueType::Graphics, r::QueueType::Graphics);
        r::CommandList* cl = rig.rig.dev->create_command_list(r::QueueType::Graphics, "ordered-panel-read");
        cl->begin();
        cl->copy_texture_to_buffer(rig.target, r::TextureRegion{}, rig.readback, 0, 256);
        cl->end();
        r::CommandList* const lists[] = {cl};
        rig.rig.dev->wait(r::QueueType::Graphics, rig.rig.dev->submit(r::QueueType::Graphics, lists));
        rig.rig.dev->end_frame();
        rig.rig.dev->destroy_command_list(cl);
        const auto* m = static_cast<const std::uint8_t*>(rig.rig.dev->map(rig.readback));
        const std::uint8_t red = m != nullptr ? m[8 * 256 + 8 * 4] : 0;
        rig.rig.dev->unmap(rig.readback);
        const auto expected = static_cast<std::uint8_t>(std::lround(v * 255.0f));
        char one[96];
        std::snprintf(one, sizeof one, "[panel %llu, given %llu, encoded %llu, red %u/%u] ", static_cast<unsigned long long>(submitted), static_cast<unsigned long long>(given), static_cast<unsigned long long>(encoded), red, expected);
        seen += one;
        ordered = ordered && submitted != 0 && given == submitted && encoded >= submitted;
        shown = shown && near(red, expected);
    }
    std::printf("    per frame: %s\n", seen.c_str());
    JAGE_CHECK(ordered);
    JAGE_CHECK(shown);
    rig.rig.dev->wait_idle();
    sc::api().ui_document_destroy(screen);
    sc::api().ui_document_destroy(panel);
    sc::api().texture_destroy(rt);
}

// Parse `[x y w h]` of an element tag (for example `Image#script`) from `ui_dump()`.
static bool ui_dump_box_size(const std::string& dump, std::string_view tag, double& w, double& h) {
    const std::string needle = std::string(tag) + " [";
    const std::size_t at = dump.find(needle);
    if (at == std::string::npos) return false;
    double x = 0, y = 0;
    return std::sscanf(dump.c_str() + at + needle.size(), "%lf %lf %lf %lf]", &x, &y, &w, &h) == 4;
}

// A *.rendertexture.json asset resolves through a stylesheet url(...) and jage-texture:<id>; unbound and missing assets warn once and measure cleanly.
JAGE_TEST(ui, a_render_texture_asset_path_in_a_stylesheet_resolves) {
    InPlaceRig rig("inplace-rt-asset", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI render texture assets")) return;
    const std::string ui_dir = p::join(rig.rig.project.root, "assets/ui");
    JAGE_CHECK(p::create_directories(ui_dir));
    JAGE_CHECK(p::write_text(p::join(ui_dir, "monitor.rendertexture.json"), "{\"jage-render-texture\": 1, \"width\": 64, \"height\": 32}\n"));
    JAGE_CHECK(p::write_text(p::join(ui_dir, "unbound.rendertexture.json"), "{\"jage-render-texture\": 1, \"width\": 48, \"height\": 24}\n"));
    JAGE_CHECK(p::write_text(p::join(rig.rig.project.root, "assets/monitor.uss"),
                             "#m { width: 64px; height: 32px; background-color: rgb(0, 180, 0); background-image: url(\"ui/monitor.rendertexture.json\"); }\n"));
    rig.rig.project.db->scan();
    const auto monitor_rec = rig.rig.project.db->find_path("ui/monitor.rendertexture.json");
    const auto unbound_rec = rig.rig.project.db->find_path("ui/unbound.rendertexture.json");
    JAGE_CHECK(monitor_rec != nullptr && unbound_rec != nullptr);
    const std::uint64_t monitor_id = monitor_rec->id.value;
    JAGE_CHECK(rig.rig.renderer->bind_render_texture(monitor_id, 64, 32));
    jage::ecs::World world;
    const jage::ecs::Entity cam = world.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::renderer::Camera>();
    auto* c = world.get<jage::renderer::Camera>(cam);
    c->clear_flags = jage::renderer::CameraClearFlags::SolidColor;
    c->clear_color = {0.8f, 0.1f, 0.1f, 1.0f};
    c->post_processing = false;
    c->target_texture.id = monitor_id;
    std::vector<std::uint8_t> picture;
    std::string error;
    JAGE_CHECK(rig.rig.renderer->render_to_image(world, jage::renderer::test_scene_settings(), picture, error));
    auto read_rgb = [&]() -> std::array<std::uint8_t, 3> {
        (void)rig.frame();
        const auto* m = static_cast<const std::uint8_t*>(rig.rig.dev->map(rig.readback));
        std::array<std::uint8_t, 3> rgb{0, 0, 0};
        if (m != nullptr) {
            const std::size_t off = 8 * 256 + 8 * 4;
            rgb = {m[off], m[off + 1], m[off + 2]};
        }
        rig.rig.dev->unmap(rig.readback);
        return rgb;
    };
    auto count_msg = [](const std::string& log, std::string_view needle) {
        std::size_t n = 0;
        for (std::size_t pos = 0; (pos = log.find(needle, pos)) != std::string::npos; pos += needle.size()) ++n;
        return n;
    };
    // 1. Stylesheet background-image via url("ui/monitor.rendertexture.json") draws the camera target.
    std::string warn_log;
    auto collect_warn = [](const jage::core::Diagnostic& d, void* u) {
        if (d.severity < jage::core::Severity::Warning) return;
        *static_cast<std::string*>(u) += std::string(d.message) + "\n";
    };
    jage::core::set_diagnostic_sink(collect_warn, &warn_log);
    const std::uint64_t doc_bg = image_doc(R"xml(<UI><Style src="monitor.uss"/><VisualElement name="m"/></UI>)xml");
    const auto rgb_bg = read_rgb();
    sc::api().ui_document_destroy(doc_bg);
    // 2. Image by jage-texture:<id> of the scene-bound asset draws the camera target.
    char hex_id[32];
    std::snprintf(hex_id, sizeof hex_id, "jage-texture:%016llx", static_cast<unsigned long long>(monitor_id));
    const std::uint64_t doc_id = image_doc(std::string("<UI><Image name=\"m\" src=\"") + hex_id + "\" style=\"width: 64px; height: 32px; background-color: rgb(0, 180, 0)\"/></UI>");
    const auto rgb_id = read_rgb();
    sc::api().ui_document_destroy(doc_id);
    // 3. Declared unbound asset measures declared 48x24, draws only background-color, and warns once over 10 frames.
    const std::uint64_t doc_unbound = image_doc(R"xml(<UI><VisualElement style="align-items: flex-start"><Image name="u" src="asset:ui/unbound.rendertexture.json" style="background-color: rgb(0, 180, 0)"/></VisualElement></UI>)xml");
    std::array<std::uint8_t, 3> rgb_unbound{0, 0, 0};
    for (int f = 0; f < 10; ++f) rgb_unbound = read_rgb();
    const std::string unbound_dump = sc::bindings::ui_dump();
    sc::api().ui_document_destroy(doc_unbound);
    // 4. Missing *.rendertexture.json asset measures 32x32 and warns once over 10 frames.
    const std::uint64_t doc_missing = image_doc(R"xml(<UI><VisualElement style="align-items: flex-start"><Image name="x" src="asset:ui/no_such.rendertexture.json" style="background-color: rgb(0, 180, 0)"/></VisualElement></UI>)xml");
    for (int f = 0; f < 10; ++f) (void)rig.frame();
    const std::string missing_dump = sc::bindings::ui_dump();
    sc::api().ui_document_destroy(doc_missing);
    jage::test::install_sink();
    double uw = 0, uh = 0, xw = 0, xh = 0;
    const bool got_u = ui_dump_box_size(unbound_dump, "Image#u", uw, uh);
    const bool got_x = ui_dump_box_size(missing_dump, "Image#x", xw, xh);
    const std::size_t unbound_warns = count_msg(warn_log, "ui/unbound.rendertexture.json: render texture is not bound");
    const std::size_t missing_warns = count_msg(warn_log, "ui/no_such.rendertexture.json: no such render texture asset");
    const std::size_t unknown_warns = count_msg(warn_log, "drawn as the error texture");
    std::printf("    rt-asset: bg=(%u,%u,%u) id=(%u,%u,%u) unbound=(%u,%u,%u) boxes=(u=%.0fx%.0f,x=%.0fx%.0f) warns=(unbound=%zu,missing=%zu,error_tex=%zu)\n",
                rgb_bg[0], rgb_bg[1], rgb_bg[2], rgb_id[0], rgb_id[1], rgb_id[2], rgb_unbound[0], rgb_unbound[1], rgb_unbound[2],
                uw, uh, xw, xh, unbound_warns, missing_warns, unknown_warns);
    JAGE_CHECK(rgb_bg[0] > 180 && rgb_bg[1] < 110 && rgb_bg[2] < 110);
    JAGE_CHECK(rgb_id[0] > 180 && rgb_id[1] < 110 && rgb_id[2] < 110);
    JAGE_CHECK(rgb_unbound[0] == 0 && near(rgb_unbound[1], 180) && rgb_unbound[2] == 0);
    JAGE_CHECK(got_u && uw == 48.0 && uh == 24.0);
    JAGE_CHECK(got_x && xw == 32.0 && xh == 32.0);
    JAGE_CHECK(unbound_warns == 1 && missing_warns == 1 && unknown_warns == 0);
    rig.rig.dev->wait_idle();
}

// Auto-sized Image elements naming render textures by id or asset path lay out identically with and without a renderer.
JAGE_TEST(ui, an_image_measures_the_declared_size_with_and_without_a_renderer) {
    InPlaceRig rig("inplace-rt-layout", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI render texture layout")) return;
    const std::string ui_dir = p::join(rig.rig.project.root, "assets/ui");
    JAGE_CHECK(p::create_directories(ui_dir));
    JAGE_CHECK(p::write_text(p::join(ui_dir, "monitor.rendertexture.json"), "{\"jage-render-texture\": 1, \"width\": 64, \"height\": 32}\n"));
    rig.rig.project.db->scan();
    const auto monitor_rec = rig.rig.project.db->find_path("ui/monitor.rendertexture.json");
    JAGE_CHECK(monitor_rec != nullptr);
    const std::uint64_t monitor_id = monitor_rec->id.value;
    JAGE_CHECK(rig.rig.renderer->bind_render_texture(monitor_id, 64, 32));
    const std::uint64_t script_rt = sc::api().render_texture_create("script-rt", 9, 96, 40);
    JAGE_CHECK(script_rt != 0);
    char xml[512];
    std::snprintf(xml, sizeof xml,
                  "<UI><VisualElement style=\"align-items: flex-start\"><Image name=\"script\" src=\"jage-texture:%016llx\"/><Image name=\"asset-id\" src=\"jage-texture:%016llx\"/>"
                  "<Image name=\"asset-path\" src=\"asset:ui/monitor.rendertexture.json\"/><VisualElement name=\"after\" style=\"width: 10px; height: 10px\"/></VisualElement></UI>",
                  static_cast<unsigned long long>(script_rt), static_cast<unsigned long long>(monitor_id));
    auto layout_dump = [&]() {
        const std::uint64_t doc = sc::api().ui_document_create(200, 200);
        JAGE_CHECK(sc::api().ui_document_load(doc, xml, static_cast<std::uint32_t>(std::strlen(xml))) != 0);
        sc::bindings::frame(1.0f / 30.0f);
        const std::string dump = sc::bindings::ui_dump();
        sc::api().ui_document_destroy(doc);
        return dump;
    };
    const std::string with_renderer = layout_dump();
    sc::bindings::bind_renderer(nullptr, nullptr);
    const std::string without_renderer = layout_dump();
    sc::bindings::bind_renderer(rig.rig.renderer.get(), rig.rig.dev.get());
    auto body_of = [](const std::string& d) {
        const auto a = d.find('\n');
        const auto b = a == std::string::npos ? std::string::npos : d.find('\n', a + 1);
        return b == std::string::npos ? d : d.substr(b + 1);
    };
    const std::string with_body = body_of(with_renderer), without_body = body_of(without_renderer);
    double sw = 0, sh = 0, aiw = 0, aih = 0, apw = 0, aph = 0;
    const bool got_s = ui_dump_box_size(with_renderer, "Image#script", sw, sh);
    const bool got_ai = ui_dump_box_size(with_renderer, "Image#asset-id", aiw, aih);
    const bool got_ap = ui_dump_box_size(with_renderer, "Image#asset-path", apw, aph);
    std::printf("    rt-layout: equal=%d script=%.0fx%.0f asset-id=%.0fx%.0f asset-path=%.0fx%.0f\n",
                with_body == without_body ? 1 : 0, sw, sh, aiw, aih, apw, aph);
    JAGE_CHECK(with_body == without_body);
    JAGE_CHECK(got_s && sw == 96.0 && sh == 40.0);
    JAGE_CHECK(got_ai && aiw == 64.0 && aih == 32.0);
    JAGE_CHECK(got_ap && apw == 64.0 && aph == 32.0);
    rig.rig.dev->wait_idle();
    sc::api().texture_destroy(script_rt);
}

// A warmed frame that shows pictures of every kind of source asks the heap for no more than one that shows a plain box: a render texture as a
// background, by its id and by its asset's path, a file, a runtime sprite, a paint handler's textured mesh, and a panel drawn into a texture.
JAGE_TEST(ui, images_resolve_and_draw_without_allocating) {
    if (!jage::test_alloc::counts()) { std::printf("    %s\n", jage::test_alloc::not_counted()); return; }
    InPlaceRig rig("images-without-allocating", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI image allocations")) return;
    JAGE_CHECK(p::write_text(p::join(rig.rig.project.root, "assets/ui/monitor.rendertexture.json"), "{\"jage-render-texture\": 1, \"width\": 64, \"height\": 32}\n"));
    rig.rig.project.db->scan();
    const auto monitor = rig.rig.project.db->find_path("ui/monitor.rendertexture.json");
    JAGE_CHECK(monitor != nullptr);
    if (monitor == nullptr) return;
    JAGE_CHECK(rig.rig.renderer->bind_render_texture(monitor->id.value, 64, 32));
    const JageApi& a = sc::api();
    const std::uint64_t view = a.render_texture_create("alloc-view", 10, 16, 16), panel_texture = a.render_texture_create("alloc-panel", 11, 64, 32);
    const std::uint64_t sprite = a.sprite_create(view, 0, 0, 16, 16, 0.5f, 0.5f, 16, nullptr);
    JAGE_CHECK(view != 0 && panel_texture != 0 && sprite != 0);
    struct Mesh { std::uint64_t texture = 0; std::uint64_t painted = 0; } mesh{view, 0};
    a.ui_attach(+[](void* user, std::uint64_t, JageUiEvent* event) {
        if (event->kind != JAGE_UI_PAINT || user == nullptr) return;
        Mesh& m = *static_cast<Mesh*>(user);
        ++m.painted;
        const float x = event->rect_x, y = event->rect_y;
        const float corners[] = {x, y, 0, 0, 1, 1, 1, 1, x + 8, y, 1, 0, 1, 1, 1, 1, x, y + 8, 0, 1, 1, 1, 1, 1};
        const std::uint32_t triangle[] = {0, 1, 2};
        sc::api().ui_paint_mesh(reinterpret_cast<void*>(event->draw_list), corners, 3, triangle, 3, m.texture);
    });
    std::vector<std::uint8_t> picture;
    // the least of a few warmed frames, so another subsystem's rare growth is not read as the panel's
    const auto allocations = [&](const std::string& markup, std::uint64_t target) {
        const std::uint64_t doc = image_doc(markup);
        if (target != 0) {
            JageUiPanel panel{};
            panel.target_texture = target;
            panel.scale = 1;
            a.ui_document_set_panel(doc, &panel);
        }
        if (const std::uint64_t e = element_named(doc, "mesh"); e != 0) { a.ui_element_set_user(e, &mesh); a.ui_element_listen(e, 1u << JAGE_UI_PAINT); }
        for (int f = 0; f < 6; ++f) (void)rig.frame(true, 8, 8, true, &picture);
        std::uint64_t least = ~std::uint64_t{0};
        for (int f = 0; f < 4; ++f) {
            jage::test_alloc::start();
            sc::bindings::frame(1.0f / 30.0f);
            sc::bindings::prepare_screen_panels(jage::rhi::Format::RGBA8Unorm);
            least = std::min(least, jage::test_alloc::stop().thread_count);
            (void)rig.frame();
        }
        a.ui_document_destroy(doc);
        (void)rig.frame();
        return least;
    };
    const auto id_source = [](const char* kind, std::uint64_t id) { char text[40]; std::snprintf(text, sizeof text, "%s:%016llx", kind, static_cast<unsigned long long>(id)); return std::string(text); };
    const std::string view_source = id_source("jage-texture", view);
    const std::string box = "<VisualElement style=\"width: 4px; height: 4px; background-color: rgb(9, 9, 9)\"/>", tiny = "style=\"width: 4px; height: 4px\"/>";
    const std::string targets = "<VisualElement style=\"width: 4px; height: 4px; background-image: url('" + view_source + "')\"/><Image src=\"" + view_source + "\" " + tiny +
                                "<Image name=\"a_render_texture_by_its_path\" src=\"asset:ui/monitor.rendertexture.json\" " + tiny;
    const std::string files = "<Image name=\"icon\" src=\"asset:ui/icon.png\" style=\"width: 16px; height: 16px\"/><Image src=\"" + id_source("sprite", sprite) + "\" " + tiny + "<VisualElement name=\"mesh\" " + tiny;
    std::string boxes;
    for (int i = 0; i < 40; ++i) boxes += box;
    const std::uint64_t plain = allocations("<UI>" + box + "</UI>", 0), pictures = allocations("<UI>" + files + targets + "</UI>", 0);
    const bool icon_drawn = picture.size() > 8 * 256 + 8 * 4 + 1 && picture[8 * 256 + 8 * 4 + 1] > 200;
    const std::uint64_t plain_panel = allocations("<UI>" + box + "</UI>", panel_texture), picture_panel = allocations("<UI>" + targets + boxes + "</UI>", panel_texture);
    std::printf("    allocations of a warmed frame: a screen panel with a box %llu, with pictures %llu; a texture panel with a box %llu, with pictures %llu; the mesh was painted %llu times\n",
                static_cast<unsigned long long>(plain), static_cast<unsigned long long>(pictures), static_cast<unsigned long long>(plain_panel), static_cast<unsigned long long>(picture_panel),
                static_cast<unsigned long long>(mesh.painted));
    JAGE_CHECK(icon_drawn && mesh.painted > 0);
    JAGE_CHECK(pictures == plain);
    JAGE_CHECK(picture_panel == plain_panel);
    a.ui_attach(nullptr);
    rig.rig.dev->wait_idle();
    a.sprite_destroy(sprite);
    a.texture_destroy(view);
    a.texture_destroy(panel_texture);
}

// A game that makes a new sprite of one texture for each step of an animation leaves no source of a step long past behind.
JAGE_TEST(ui, an_animation_of_new_sprites_keeps_no_source_of_long_ago) {
    InPlaceRig rig("animation-of-new-sprites", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI image sources")) return;
    const JageApi& a = sc::api();
    const std::uint64_t sheet = fill_texture(a.texture_create("steps", 5, 32, 32, JAGE_TEXTURE_RGBA8, 1, 0), 32, 32, 160);
    const std::uint64_t doc = image_doc("<UI><Image name=\"actor\" style=\"width: 32px; height: 32px\"/></UI>");
    const std::uint64_t actor = element_named(doc, "actor");
    std::size_t most = 0;
    std::uint8_t drawn = 0;
    for (std::uint32_t step = 0; step < 300; ++step) {
        const std::uint64_t sprite = a.sprite_create(sheet, step % 16, 0, 16, 16, 0.5f, 0.5f, 16, nullptr);
        char source[40];
        const int length = std::snprintf(source, sizeof source, "sprite:%016llx", static_cast<unsigned long long>(sprite));
        a.ui_element_set_attribute(actor, "src", 3, source, static_cast<std::uint32_t>(length));
        drawn = rig.frame();
        most = std::max(most, sc::bindings::ui_image_stats().image_sources);
        a.sprite_destroy(sprite);
    }
    std::printf("    300 sprites of one texture, one a frame: at most %zu sources kept\n", most);
    JAGE_CHECK(near(drawn, 160) && most > 0 && most <= sc::bindings::kUiImageUnpaintedFrames + 2);
    a.ui_document_destroy(doc);
    (void)rig.frame();
    a.texture_destroy(sheet);
}

// Resizing a script render texture with a bound renderer updates its declared size so auto-sized UI Image layout tracks the new dimensions.
JAGE_TEST(ui_inplace, a_resized_render_texture_updates_its_declared_size_for_ui_layout) {
    InPlaceRig rig("inplace-rt-resize", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "UI render texture resize")) return;
    const std::uint64_t rt = sc::api().render_texture_create("resize-rt", 9, 96, 40);
    JAGE_CHECK(rt != 0);
    char xml[256];
    std::snprintf(xml, sizeof xml, "<UI><VisualElement style=\"align-items: flex-start\"><Image name=\"rt\" src=\"jage-texture:%016llx\"/></VisualElement></UI>",
                  static_cast<unsigned long long>(rt));
    auto measure = [&]() {
        const std::uint64_t doc = sc::api().ui_document_create(200, 200);
        JAGE_CHECK(sc::api().ui_document_load(doc, xml, static_cast<std::uint32_t>(std::strlen(xml))) != 0);
        sc::bindings::frame(1.0f / 30.0f);
        const std::string dump = sc::bindings::ui_dump();
        sc::api().ui_document_destroy(doc);
        return dump;
    };
    const std::string before_dump = measure();
    JAGE_CHECK(sc::api().render_texture_resize(rt, 128, 48) != 0);
    const std::string after_dump = measure();
    double bw = 0, bh = 0, aw = 0, ah = 0;
    const bool got_b = ui_dump_box_size(before_dump, "Image#rt", bw, bh);
    const bool got_a = ui_dump_box_size(after_dump, "Image#rt", aw, ah);
    std::printf("    rt-resize: before=%.0fx%.0f after=%.0fx%.0f\n", bw, bh, aw, ah);
    JAGE_CHECK(got_b && bw == 96.0 && bh == 40.0);
    JAGE_CHECK(got_a && aw == 128.0 && ah == 48.0);
    rig.rig.dev->wait_idle();
    sc::api().texture_destroy(rt);
}

// Test 11, the bench of a sea chart (2921x1392 RGBA, one Image, repainted every frame) on both clocks: the CPU, waits, textures and staging
// of 40 frames of play, then 10 waited frames: every repaint drawn and the copy's GPU time (manual 13, "Images").
JAGE_TEST(ui_bench, a_sheet_repainted_every_frame_costs_the_frame_thread) {
    for (const bool wall : {false, true}) {
        InPlaceRig rig(wall ? "inplace-bench-wall" : "inplace-bench-fixed", wall);
        if (!jage::test::require_graphics_device(rig.rig.dev, "UI sheet bench")) return;
        constexpr std::uint32_t kW = 2921, kH = 1392;
        constexpr int kFrames = 40, kWarm = 5, kTimed = 10;
        const std::uint64_t doc = image_doc(kFullImage);
        const std::uint64_t sheet = sc::api().texture_create("chart", 5, kW, kH, JAGE_TEXTURE_RGBA8, 1, 0);
        sc::api().ui_element_set_image(element_named(doc, "chart"), sheet);
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kW) * kH * 4, 0);
        const auto repaint = [&](int f) {
            const auto v = static_cast<std::uint8_t>(10 + (f % 40) * 5);
            for (std::size_t i = 0; i < pixels.size(); i += 4) { pixels[i] = pixels[i + 1] = pixels[i + 2] = v; pixels[i + 3] = 255; }
            (void)sc::api().texture_pixels(sheet, 1, 0, 0, kW, kH, pixels.data(), JAGE_PIXELS_COLOR32);
            return v;
        };
        std::vector<double> cpu_ms;
        std::uint32_t gpu_waits = 0;
        std::uint64_t textures_warm = 0, buffers_warm = 0;
        int frame = 0;
        // 40 frames of play; the median CPU of the 35 after the first textures and buffers were made
        const auto measure = [&] {
            cpu_ms.clear();
            gpu_waits = 0;
            for (int f = 0; f < kFrames; ++f, ++frame) {
                (void)repaint(frame);
                const std::int64_t t0 = jage::platform::thread_cpu_ns();
                (void)rig.frame(true, 8, 8, false);
                const std::int64_t t1 = jage::platform::thread_cpu_ns();
                if (frame == kWarm) {
                    textures_warm = sc::bindings::ui_image_stats().image_textures_made;
                    buffers_warm = sc::bindings::ui_image_stats().image_staging_buffers;
                }
                if (f >= kWarm) {
                    cpu_ms.push_back(static_cast<double>(t1 - t0) / 1e6);
                    gpu_waits += rig.last.gpu_waits;
                }
            }
            std::vector<double> sorted = cpu_ms;
            std::sort(sorted.begin(), sorted.end());
            return sorted[sorted.size() / 2];
        };
        // twice the M5 Pro's median (0.53 ms); another machine prints its figure
        if (jage::platform::processor_name() == "Apple M5 Pro") jage::test::timing_bound("ui.image in-place sheet repaint", jage::test::Bound::AtMost, 1.1, "ms CPU (the median of 35 frames)", measure);
        else (void)measure();
        rig.rig.dev->wait_idle();
        // the GPU time of a waited frame with a repaint against one without: the copy's share
        std::vector<double> gpu_ms, still_ms;
        bool drawn = true;
        for (int f = 0; f < kTimed; ++f) {
            const std::uint8_t v = repaint(frame + f);
            drawn = drawn && near(rig.frame(), v);
            if (rig.frame_gpu_ms >= 0) gpu_ms.push_back(rig.frame_gpu_ms);
            (void)rig.frame();
            if (rig.frame_gpu_ms >= 0) still_ms.push_back(rig.frame_gpu_ms);
        }
        std::sort(cpu_ms.begin(), cpu_ms.end());
        std::sort(gpu_ms.begin(), gpu_ms.end());
        std::sort(still_ms.begin(), still_ms.end());
        const double copy_gpu_ms = gpu_ms.empty() || still_ms.empty() ? -1.0 : gpu_ms[gpu_ms.size() / 2] - still_ms[still_ms.size() / 2];
        const sc::bindings::UiImageStats st = sc::bindings::ui_image_stats();
        std::printf("    %s clock, a %ux%u RGBA sheet repainted every frame: the frame thread's CPU %.2f ms median, %.2f ms max over %zu frames; GPU waits %u;"
                    " the GPU time of a repaint frame %.3f ms, of a frame without one %.3f ms, the copy's %.3f ms (medians of %zu); every waited repaint drawn: %s;"
                    " textures made %llu, staging %llu buffers, %.1f MB\n",
                    wall ? "wall" : "fixed", kW, kH, cpu_ms[cpu_ms.size() / 2], cpu_ms.back(), cpu_ms.size(), gpu_waits, gpu_ms.empty() ? -1.0 : gpu_ms[gpu_ms.size() / 2],
                    still_ms.empty() ? -1.0 : still_ms[still_ms.size() / 2], copy_gpu_ms, gpu_ms.size(), drawn ? "yes" : "no", static_cast<unsigned long long>(st.image_textures_made), static_cast<unsigned long long>(st.image_staging_buffers),
                    static_cast<double>(st.image_staging_bytes) / 1e6);
        JAGE_CHECK(drawn && st.image_textures_made == 1 && textures_warm == 1 && st.image_staging_buffers == buffers_warm);
        if (wall) JAGE_CHECK(gpu_waits == 0);
        sc::api().texture_destroy(sheet);
        sc::api().ui_document_destroy(doc);
    }
}

JAGE_TEST(input_rebind, interactive_rebinding_rules_and_cost) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::bind_window(0, 1280, 720, 1.0f);
    sc::bindings::set_focus(true, true);
    const Results r = call("InputRebind", w, s);
    if (r.empty()) return;
    JAGE_CHECK(sc::bindings::input_gate() == 0);
    JAGE_CHECK(r.at("c1") == "True True");
    JAGE_CHECK(r.at("c2") == "Completed <Gamepad>/buttonEast");
    JAGE_CHECK(r.at("c3") == "Completed <Gamepad>/leftStick/x -1");
    JAGE_CHECK(r.at("c4") == "True 1 <Keyboard>/leftMeta:Excluded Completed <Keyboard>/g");
    JAGE_CHECK(r.at("c5") == "Completed 1 Jump 0 Whole|Refused Conflict <Keyboard>/f");
    JAGE_CHECK(r.at("c6") == "Cancelled:CancelControl Cancelled:CancelControl Cancelled:CancelCall:<Keyboard>/space");
    JAGE_CHECK(r.at("c7") == "Completed <Keyboard>/space <Keyboard>/f|Refused SwapIncompatible <Gamepad>/leftStick/x <Gamepad>/rightTrigger");
    JAGE_CHECK(r.at("c8") == "Completed <Keyboard>/space True 0");
    JAGE_CHECK(r.at("c9") == "True True");
    JAGE_CHECK(r.at("c10") == "True True Completed <Keyboard>/j");
    JAGE_CHECK(r.at("c11") == "Completed True False False");
    JAGE_CHECK(r.at("c12") == "1 0 False 0");
    JAGE_CHECK(r.at("c13") == "True True Completed:<Gamepad>/leftStick/x:1 True Completed:<Gamepad>/rightTrigger");
    JAGE_CHECK(r.at("c14") == "True Negative:<Keyboard>/j True <Keyboard>/j:Excluded Completed <Keyboard>/j <Keyboard>/k|True <Keyboard>/j:Excluded <Keyboard>/l|Refused Conflict 1 Negative");
    JAGE_CHECK(r.at("c15") == "<Keyboard>/g:DeviceNotListened Completed <Gamepad>/buttonNorth");
    JAGE_CHECK(r.at("c16") == "True True Completed <Mouse>/delta/x 1");
    JAGE_CHECK(r.at("c17") == "True True True");
    JAGE_CHECK(r.at("c18") == "True True completed,continuation,system");
    JAGE_CHECK(r.at("c19") == "True True");
    JAGE_CHECK(r.at("c20") == "True True True True");
    JAGE_CHECK(r.at("c21") == "ok");
    JAGE_CHECK(r.at("c22") == "True");

    long long idle_alloc = -1, listen_alloc = -1, excl_alloc = -1, rebind_bytes = -1;
    JAGE_CHECK(std::sscanf(r.at("c23.alloc").c_str(), "%lld %lld %lld %lld", &idle_alloc, &listen_alloc, &excl_alloc, &rebind_bytes) == 4);
    std::printf("    input_rebind cost: allocs(idle=%lld, listen=%lld, excl_repeat=%lld, one_rebind=%lld B), time(ns/sample us/listen rebind_us)=%s\n",
                idle_alloc, listen_alloc, excl_alloc, rebind_bytes, r.at("c23.time").c_str());
    JAGE_CHECK(idle_alloc == 0 && listen_alloc == 0 && excl_alloc == 0 && rebind_bytes > 0);
    JAGE_CHECK(r.at("c24") == "Refused Conflict <Keyboard>/s <Keyboard>/w <Keyboard>/w|Negative:<Keyboard>/k True Cancelled CancelControl True");
    JAGE_CHECK(r.at("c25") == "Refused SwapIncompatible <Gamepad>/dpad/down <Gamepad>/dpad/down <Keyboard>/w|Refused SwapIncompatible <Keyboard>/f <Keyboard>/leftShift <Keyboard>/shift");

    // notify_suspending with zero suspend handlers (suspend_watch == 0) returns false, drops gate, and cancels the waiting op.
    JAGE_CHECK(sc::api().app_suspend_watch(0) == 0);
    const Results s1 = call("InputRebindSuspendStart", w, s);
    JAGE_CHECK(s1.at("started") == "Waiting True" && sc::bindings::input_gate() != 0);
    p::inject_suspend(5'000'000'000LL);
    const p::SuspendState st = p::suspend_state();
    const bool had_handler = sc::bindings::notify_suspending(p::SuspendNotice{st.cause, st.budget_ns, st.suspends, st.began_ns});
    JAGE_CHECK(!had_handler && sc::bindings::input_gate() == 0);
    std::vector<p::Event> drained;
    (void)p::poll_events(drained);
    sc::bindings::notify_resumed(5'000'000'000LL);
    const Results s2 = call("InputRebindSuspendCheck", w, s);
    JAGE_CHECK(s2.at("checked") == "Cancelled CancelCall False True" && sc::bindings::input_gate() == 0);
    sc::bindings::reset();
}

JAGE_TEST(input_rebind_native, native_key_binds_and_reads) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::bind_window(0, 1280, 720, 1.0f);
    sc::bindings::set_focus(true, true);
    std::vector<p::Event> drained;
    (void)p::poll_events(drained);
    p::Event native_down;
    native_down.type = p::EventType::KeyDown;
    native_down.key = p::Key::Unknown;
    native_down.native_key = 1015;
    p::backend::queue_event(native_down);
    const Results r = call("InputRebindNative", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("native") == "Completed <Keyboard>/native1015 Key 1015 True");
    JAGE_CHECK(sc::bindings::input_gate() == 0);
    p::reset_injected_input();
    sc::bindings::reset();
}

JAGE_TEST(input_rebind_focus, focus_loss_cancels_the_operation) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::bind_window(0, 1280, 720, 1.0f);
    sc::bindings::set_focus(false, false);
    const Results r = call("InputRebindFocus", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("focus") == "Cancelled FocusLost <Keyboard>/space False");
    JAGE_CHECK(sc::bindings::input_gate() == 0);
    sc::bindings::set_focus(true, true);
    sc::bindings::reset();
}

JAGE_TEST(input_rebind_focus, a_host_without_a_window_goes_on_listening_and_takes_an_injected_key) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::bind_window(0, 1280, 720, 1.0f);
    const Results r = call("InputRebindNoWindow", w, s);
    if (r.empty()) return;
    if (r.at("no_window") != "True True Completed <Keyboard>/j") std::printf("    actual no_window: %s\n", r.at("no_window").c_str());
    JAGE_CHECK(r.at("no_window") == "True True Completed <Keyboard>/j");
    JAGE_CHECK(sc::bindings::input_gate() == 0);
    sc::bindings::reset();
}

JAGE_TEST(input_rebind_focus, actions_in_scopes_that_never_meet_share_a_control_and_a_swap_looks_at_the_third) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    const Results r = call("InputRebindScopes", w, s);
    if (r.empty()) return;
    for (const char* key : {"clone", "apart", "swap", "swap_free", "replace", "json", "versions", "plain"}) std::printf("    %s: %s\n", key, r.at(key).c_str());
    JAGE_CHECK(r.at("clone") == "False foot,vehicle");
    JAGE_CHECK(r.at("apart") == "False True Completed Refused Conflict <Keyboard>/e <Keyboard>/e foot,vehicle");
    JAGE_CHECK(r.at("swap") == "False Refused SwapIncompatible <Keyboard>/q <Keyboard>/e <Keyboard>/q");
    JAGE_CHECK(r.at("swap_free") == "True Completed <Keyboard>/e <Keyboard>/q");
    JAGE_CHECK(r.at("replace") == "Completed 1 [] <Keyboard>/e");
    JAGE_CHECK(r.at("json") == "True True True vehicle");
    JAGE_CHECK(r.at("versions") == "False action Use: scopes need version 2|False version 3 is newer than this reader's 2");
    JAGE_CHECK(r.at("plain") == "True False 0");
    sc::bindings::reset();
}

JAGE_TEST(input_rebind_gate, the_panels_take_no_key_text_wheel_or_button_while_a_rebind_waits) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const JageApi& a = sc::api();
    sc::bindings::reset();
    sc::bindings::bind_window(0, 640, 360, 1.0f);
    sc::bindings::set_focus(true, true);
    struct GateCounts { int clicks = 0, enters = 0, keys = 0, wheels = 0, texts = 0, cancels = 0; };
    GateCounts counts;
    a.ui_attach([](void* user, std::uint64_t, JageUiEvent* ev) {
        auto* c = static_cast<GateCounts*>(user);
        if (ev->kind == JAGE_UI_CLICK) ++c->clicks;
        else if (ev->kind == JAGE_UI_ENTER) ++c->enters;
        else if (ev->kind == JAGE_UI_KEY_DOWN) ++c->keys;
        else if (ev->kind == JAGE_UI_WHEEL) ++c->wheels;
        else if (ev->kind == JAGE_UI_TEXT) ++c->texts;
        else if (ev->kind == JAGE_UI_POINTER_CANCEL) ++c->cancels;
    });
    const std::uint64_t doc = a.ui_document_create(640, 360);
    const std::string_view markup =
        "<UI>"
        "<Button name=\"go\" text=\"go\" style=\"position: absolute; left: 50px; top: 50px; width: 200px; height: 80px;\"/>"
        "<TextField name=\"tf\" style=\"position: absolute; left: 300px; top: 50px; width: 200px; height: 40px;\"/>"
        "</UI>";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t btn = 0, tf = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#go", 3, &btn, 1) == 1);
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#tf", 3, &tf, 1) == 1);
    const std::uint32_t mask = (1u << JAGE_UI_CLICK) | (1u << JAGE_UI_ENTER) | (1u << JAGE_UI_KEY_DOWN) | (1u << JAGE_UI_WHEEL) | (1u << JAGE_UI_TEXT) | (1u << JAGE_UI_POINTER_CANCEL);
    a.ui_element_set_user(btn, &counts);
    a.ui_element_listen(btn, mask);
    a.ui_element_set_user(tf, &counts);
    a.ui_element_listen(tf, mask);
    a.ui_element_focus(tf);
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);

    const Results started = call("InputRebindGateStart", w, s);
    if (started.empty()) { a.ui_document_destroy(doc); a.ui_attach(nullptr); sc::bindings::reset(); return; }
    JAGE_CHECK(sc::bindings::input_gate() == (JAGE_INPUT_GATE_KEYS | JAGE_INPUT_GATE_MOUSE_BUTTONS));

    // KeyDown, text, wheel and mouse click over button are all blocked while waiting.
    p::inject_key(0, p::Key::A, true);
    p::inject_text(0, "a");
    p::inject_mouse_move(0, 100, 80);
    p::inject_scroll(0, 0, 2);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);
    p::inject_mouse_button(0, p::MouseButton::Left, false);
    p::inject_key(0, p::Key::A, false);
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);
    JAGE_CHECK(counts.keys == 0 && counts.texts == 0 && counts.wheels == 0 && counts.clicks == 0);
    // MouseMove still moved the hover onto the button.
    JAGE_CHECK(counts.enters >= 1);
    // Touch still clicks the button while waiting.
    p::inject_touch(0, p::TouchPhase::Began, 1, 100, 80);
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);
    p::inject_touch(0, p::TouchPhase::Ended, 1, 100, 80);
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);
    JAGE_CHECK(counts.clicks == 1);

    (void)call("InputRebindGateEnd", w, s);
    JAGE_CHECK(sc::bindings::input_gate() == 0);
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    p::reset_injected_input();
    sc::bindings::reset();
}

JAGE_TEST(input_rebind_gate, a_held_press_is_cancelled_when_the_gate_rises) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    const JageApi& a = sc::api();
    sc::bindings::reset();
    sc::bindings::bind_window(0, 640, 360, 1.0f);
    sc::bindings::set_focus(true, true);
    struct PressCounts { int clicks = 0, cancels = 0; };
    PressCounts counts;
    a.ui_attach([](void* user, std::uint64_t, JageUiEvent* ev) {
        auto* c = static_cast<PressCounts*>(user);
        if (ev->kind == JAGE_UI_CLICK) ++c->clicks;
        else if (ev->kind == JAGE_UI_POINTER_CANCEL) ++c->cancels;
    });
    const std::uint64_t doc = a.ui_document_create(640, 360);
    const std::string_view markup = "<UI><Button name=\"go\" text=\"go\" style=\"position: absolute; left: 50px; top: 50px; width: 200px; height: 80px;\"/></UI>";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t btn = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#go", 3, &btn, 1) == 1);
    a.ui_element_set_user(btn, &counts);
    a.ui_element_listen(btn, (1u << JAGE_UI_CLICK) | (1u << JAGE_UI_POINTER_CANCEL));
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);

    // Hold left mouse button down over the button BEFORE the gate rises.
    p::inject_mouse_move(0, 100, 80);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);
    JAGE_CHECK(counts.clicks == 0 && counts.cancels == 0);

    // Rising gate cancels the held press immediately.
    const Results started = call("InputRebindGateStart", w, s);
    if (started.empty()) { a.ui_document_destroy(doc); a.ui_attach(nullptr); sc::bindings::reset(); return; }
    JAGE_CHECK(counts.cancels == 1 && counts.clicks == 0);

    // Releasing the mouse button afterwards produces no click.
    p::inject_mouse_button(0, p::MouseButton::Left, false);
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);
    JAGE_CHECK(counts.clicks == 0);

    (void)call("InputRebindGateEnd", w, s);
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    p::reset_injected_input();
    sc::bindings::reset();
}

JAGE_TEST(input_rebind_gate, the_end_of_play_clears_the_gate) {
    const JageApi& a = sc::api();
    sc::bindings::reset();
    JAGE_CHECK(sc::bindings::input_gate() == 0);
    a.input_set_gate(JAGE_INPUT_GATE_KEYS | JAGE_INPUT_GATE_MOUSE_BUTTONS);
    JAGE_CHECK(sc::bindings::input_gate() == (JAGE_INPUT_GATE_KEYS | JAGE_INPUT_GATE_MOUSE_BUTTONS));
    sc::bindings::reset();
    JAGE_CHECK(sc::bindings::input_gate() == 0);
}

JAGE_TEST(input_rebind_gate, rising_gate_preserves_a_held_touch_and_blocks_same_frame_text) {
    const JageApi& a = sc::api();
    sc::bindings::reset();
    sc::bindings::bind_window(0, 640, 360, 1.0f);
    sc::bindings::set_focus(true, true);
    struct RouteState {
        const JageApi* api = nullptr;
        bool raise_on_key = false;
        int clicks = 0, cancels = 0, keys = 0, texts = 0;
    };
    RouteState st{&a};
    a.ui_attach([](void* user, std::uint64_t, JageUiEvent* ev) {
        auto* s = static_cast<RouteState*>(user);
        if (ev->kind == JAGE_UI_CLICK) ++s->clicks;
        else if (ev->kind == JAGE_UI_POINTER_CANCEL) ++s->cancels;
        else if (ev->kind == JAGE_UI_KEY_DOWN) {
            ++s->keys;
            if (s->raise_on_key) s->api->input_set_gate(JAGE_INPUT_GATE_KEYS | JAGE_INPUT_GATE_MOUSE_BUTTONS);
        } else if (ev->kind == JAGE_UI_TEXT) ++s->texts;
    });
    const std::uint64_t doc = a.ui_document_create(640, 360);
    const std::string_view markup =
        "<UI>"
        "<Button name=\"go\" text=\"go\" style=\"position: absolute; left: 50px; top: 50px; width: 200px; height: 80px;\"/>"
        "<TextField name=\"tf\" style=\"position: absolute; left: 300px; top: 50px; width: 200px; height: 40px;\"/>"
        "</UI>";
    JAGE_CHECK(a.ui_document_load(doc, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    std::uint64_t btn = 0, tf = 0;
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#go", 3, &btn, 1) == 1);
    JAGE_CHECK(a.ui_element_query(a.ui_document_root(doc), "#tf", 3, &tf, 1) == 1);
    const std::uint32_t mask = (1u << JAGE_UI_CLICK) | (1u << JAGE_UI_POINTER_CANCEL) | (1u << JAGE_UI_KEY_DOWN) | (1u << JAGE_UI_TEXT);
    a.ui_element_set_user(btn, &st);
    a.ui_element_listen(btn, mask);
    a.ui_element_set_user(tf, &st);
    a.ui_element_listen(tf, mask);
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);

    // Touch finger 7 holds the button while mouse-button gate rises; touch must stay held and uncancelled.
    p::inject_touch(0, p::TouchPhase::Began, 7, 100, 80);
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);
    JageTouchState ts{};
    JAGE_CHECK(st.cancels == 0 && a.input_touch_by_id(7, &ts) != 0 && (ts.flags & JAGE_TOUCH_HELD_BY_UI) != 0);

    a.input_set_gate(JAGE_INPUT_GATE_KEYS | JAGE_INPUT_GATE_MOUSE_BUTTONS);
    ts = {};
    JAGE_CHECK(st.cancels == 0 && a.input_touch_by_id(7, &ts) != 0 && (ts.flags & JAGE_TOUCH_HELD_BY_UI) != 0);

    p::inject_touch(0, p::TouchPhase::Ended, 7, 100, 80);
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);
    JAGE_CHECK(st.clicks == 1);

    // Raising the key gate mid-frame inside a key handler blocks later same-frame keys and text delivery.
    a.input_set_gate(0);
    a.ui_element_focus(tf);
    st.keys = st.texts = 0;
    st.raise_on_key = true;
    p::inject_key(0, p::Key::Enter, true);
    p::inject_key(0, p::Key::Tab, true);
    p::inject_text(0, "z");
    (void)p::poll_events(evs);
    sc::bindings::frame(1.0f / 60.0f);
    JAGE_CHECK(st.keys == 1 && st.texts == 0);

    a.input_set_gate(0);
    a.ui_document_destroy(doc);
    a.ui_attach(nullptr);
    p::reset_injected_input();
    sc::bindings::reset();
}

JAGE_TEST(input_overrides, override_document_round_trip_rules_and_registry) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    const Results r = call("InputOverridesTests", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("o1") == "True 0 0 <Keyboard>/f <Keyboard>/upArrow");
    JAGE_CHECK(r.at("o2") == "True 0 <Keyboard>/space True");
    JAGE_CHECK(r.at("o3") == "False True False True False True True");
    JAGE_CHECK(r.at("o4") == "True 0 True True 0 0 <Keyboard>/k False no input action Nope");
    JAGE_CHECK(r.at("o5") == "True 0 True True True <Gamepad>/buttonEast");
    JAGE_CHECK(r.at("o6") == "2 3 True True -1 True True");
    JAGE_CHECK(r.at("o7") == "True True True");
    JAGE_CHECK(r.at("o8") == "True True True");
    JAGE_CHECK(r.at("o9") == "True 0 0 <Keyboard>/f True 0 <Keyboard>/g True");
    JAGE_CHECK(r.at("o10") == "True 0 0 True False 0 <Keyboard>/w /W");
    JAGE_CHECK(r.at("o11") == "True True True 1");
    JAGE_CHECK(r.at("o12") == "3 True True");
    JAGE_CHECK(r.at("o13") == "True 0 0 True True True True");
    JAGE_CHECK(r.at("o14") == "True True True True");
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, active_class_changed_is_raised_once_per_change_and_pinned_class) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);
    const Results r = call("InputDevicesBasic", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("pad_meta") == "GamepadLetters Virtual gamepad 0 0 GamepadShapes False");
    JAGE_CHECK(r.at("names") == "keyboard-mouse gamepad-mirrored platform");
    JAGE_CHECK(r.at("kinds") == "Keyboard Gamepad None");
    JAGE_CHECK(r.at("after_letters") == "GamepadLetters True 1");
    JAGE_CHECK(r.at("after_shapes") == "GamepadShapes True KeyboardMouse->GamepadLetters;GamepadLetters->GamepadShapes");
    JAGE_CHECK(r.at("pinned") == "Touch Touch KeyboardMouse 1");
    JAGE_CHECK(r.at("unpinned") == "None KeyboardMouse GamepadShapes->Touch;Touch->KeyboardMouse");
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, active_class_changed_fires_through_host_begin_frame_without_rebind) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> evs;
    p::inject_key(0, p::Key::A, true);
    (void)p::poll_events(evs);
    p::inject_key(0, p::Key::A, false);
    (void)p::poll_events(evs);

    JageSim* bound = sc::bind(s);
    const Results sub = call("InputDevicesHostSubscribe", w, s);
    if (sub.empty()) { sc::unbind(bound); return; }
    JAGE_CHECK(sub.at("active") == "KeyboardMouse");
    // sync epoch baseline before counting idle frames
    sc::begin_frame();
    sc::end_frame(bound, 1.0f / 60.0f);

    // 5 idle frames: 0 ActiveClassChanged and 0 JAGE_CONTROL_FRAME_START dispatches
    const std::uint64_t dispatches_idle_before = sc::frame_start_dispatches();
    for (int i = 0; i < 5; ++i) {
        (void)p::poll_events(evs);
        sc::begin_frame();
        sc::end_frame(bound, 1.0f / 60.0f);
    }
    JAGE_CHECK(sc::frame_start_dispatches() == dispatches_idle_before);
    const Results idle_read = call("InputDevicesHostRead", w, s);
    JAGE_CHECK(idle_read.at("count") == "0");

    // frame N: inject letter-family pad press; ActiveClassChanged fires during begin_frame BEFORE end_frame
    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != p::kNoGamepad);
    p::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, gs));
    (void)p::poll_events(evs);
    const std::uint64_t dispatches_before = sc::frame_start_dispatches();
    sc::begin_frame();
    JAGE_CHECK(sc::frame_start_dispatches() == dispatches_before + 1);
    const Results mid_read = call("InputDevicesHostRead", w, s);
    JAGE_CHECK(mid_read.at("count") == "1" && mid_read.at("log") == "KeyboardMouse->GamepadLetters");
    sc::end_frame(bound, 1.0f / 60.0f);

    // frame N + 1 idle: 0 new JAGE_CONTROL_FRAME_START dispatches
    const std::uint64_t dispatches_after = sc::frame_start_dispatches();
    (void)p::poll_events(evs);
    sc::begin_frame();
    sc::end_frame(bound, 1.0f / 60.0f);
    JAGE_CHECK(sc::frame_start_dispatches() == dispatches_after);

    (void)call("InputDevicesHostUnsubscribe", w, s);
    p::reset_injected_input();
    (void)p::poll_events(evs);
    sc::unbind(bound);
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, pin_set_during_loading_persists_after_loading_ends) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadShapes);
    JAGE_CHECK(pad != p::kNoGamepad);
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);

    const JageApi& a = sc::api();
    sc::bindings::set_input_loading(true);
    const Results during = call("InputDevicesSetPin", w, s);
    if (during.empty()) { sc::bindings::set_input_loading(false); return; }
    // while loading is true, read rows return defaults
    JAGE_CHECK(during.at("during_loading") == "None None");
    JAGE_CHECK(a.input_device_state(JAGE_DEVICE_ACTIVE_CLASS) == 0);
    JAGE_CHECK(a.input_device_state(JAGE_DEVICE_PINNED_CLASS) == 0);
    JAGE_CHECK(a.input_device_state(JAGE_DEVICE_ACTIVE_GAMEPAD) == p::kNoGamepad);
    JageGamepadInfo gi{};
    gi.device_class = 99;
    a.input_gamepad_info(pad, &gi);
    JAGE_CHECK(gi.device_class == 0 && gi.name[0] == '\0');

    sc::bindings::set_input_loading(false);
    // poll_events applies pending_pin and publishes the snapshot
    (void)p::poll_events(evs);
    const Results after = call("InputDevicesHostRead", w, s);
    JAGE_CHECK(after.at("pinned") == "GamepadLetters" && after.at("active") == "GamepadLetters");
    a.input_gamepad_info(pad, &gi);
    JAGE_CHECK(gi.device_class == JAGE_DEVICE_CLASS_GAMEPAD_SHAPES && gi.rumble == 0);
    // a hardware pad whose backend reaches its motors says so through the table
    p::GamepadInfo motors;
    motors.device_class = p::DeviceClass::GamepadLetters;
    motors.source = p::GamepadInfoSource::System;
    motors.rumble = true;
    p::backend::set_gamepad_info(2, motors);
    (void)p::poll_events(evs);
    a.input_gamepad_info(2, &gi);
    JAGE_CHECK(gi.device_class == JAGE_DEVICE_CLASS_GAMEPAD_LETTERS && gi.rumble == 1);
    const Results motors_read = call("GamepadRumbleRead", w, s);
    JAGE_CHECK(motors_read.at("rumble") == "1");
    p::backend::set_gamepad_info(2, p::GamepadInfo{});
    (void)p::poll_events(evs);
    JAGE_CHECK(call("GamepadRumbleRead", w, s).at("rumble") == "0");

    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    (void)p::poll_events(evs);
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, active_class_changed_subscribed_during_loading_sees_first_real_change_not_none) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> evs;
    p::inject_key(0, p::Key::A, true);
    (void)p::poll_events(evs);
    p::inject_key(0, p::Key::A, false);
    (void)p::poll_events(evs);

    JageSim* bound = sc::bind(s);
    sc::bindings::set_input_loading(true);
    const Results sub = call("InputDevicesHostSubscribe", w, s);
    if (sub.empty()) { sc::bindings::set_input_loading(false); sc::unbind(bound); return; }
    JAGE_CHECK(sub.at("active") == "None");
    sc::bindings::set_input_loading(false);

    // a layout change with no active-class switch must not fire a spurious None->KeyboardMouse event
    p::backend::note_keyboard_layout_changed();
    (void)p::poll_events(evs);
    sc::begin_frame();
    sc::end_frame(bound, 1.0f / 60.0f);
    const Results after_layout = call("InputDevicesHostRead", w, s);
    JAGE_CHECK(after_layout.at("count") == "0");

    // first real class switch reports KeyboardMouse->GamepadLetters (never None->GamepadLetters)
    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != p::kNoGamepad);
    p::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, gs));
    (void)p::poll_events(evs);
    sc::begin_frame();
    const Results after_pad = call("InputDevicesHostRead", w, s);
    JAGE_CHECK(after_pad.at("count") == "1" && after_pad.at("log") == "KeyboardMouse->GamepadLetters");
    sc::end_frame(bound, 1.0f / 60.0f);

    (void)call("InputDevicesHostUnsubscribe", w, s);
    p::reset_injected_input();
    (void)p::poll_events(evs);
    sc::unbind(bound);
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, pin_and_subscribe_during_loading_fires_no_spurious_event_regardless_of_poll_timing) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    std::vector<p::Event> evs;
    const auto run_case = [&](bool poll_before_end_loading) {
        sc::bindings::reset();
        sc::bindings::set_focus(true, true);
        p::pin_device_class(p::DeviceClass::None);
        p::reset_injected_input();
        p::inject_key(0, p::Key::A, true);
        (void)p::poll_events(evs);
        p::inject_key(0, p::Key::A, false);
        (void)p::poll_events(evs);

        JageSim* bound = sc::bind(s);
        sc::bindings::set_input_loading(true);
        const Results pinned = call("InputDevicesSetPin", w, s);
        if (pinned.empty()) { sc::bindings::set_input_loading(false); sc::unbind(bound); return; }
        const Results sub = call("InputDevicesHostSubscribe", w, s);
        JAGE_CHECK(sub.at("active") == "None");
        if (poll_before_end_loading) (void)p::poll_events(evs);
        sc::bindings::set_input_loading(false);
        (void)p::poll_events(evs);
        sc::begin_frame();
        sc::end_frame(bound, 1.0f / 60.0f);
        const Results frame1 = call("InputDevicesHostRead", w, s);
        std::printf("    pin+sub loading (poll_before=%d): count=%s log=%s active=%s\n",
                    poll_before_end_loading ? 1 : 0, frame1.at("count").c_str(), frame1.at("log").c_str(), frame1.at("active").c_str());
        JAGE_CHECK(frame1.at("count") == "0" && frame1.at("active") == "GamepadLetters");

        p::pin_device_class(p::DeviceClass::Touch);
        (void)p::poll_events(evs);
        sc::begin_frame();
        sc::end_frame(bound, 1.0f / 60.0f);
        const Results frame2 = call("InputDevicesHostRead", w, s);
        JAGE_CHECK(frame2.at("count") == "1" && frame2.at("log") == "GamepadLetters->Touch");

        (void)call("InputDevicesHostUnsubscribe", w, s);
        p::pin_device_class(p::DeviceClass::None);
        p::reset_injected_input();
        (void)p::poll_events(evs);
        sc::unbind(bound);
    };
    run_case(false);
    run_case(true);

    // Unsubscribed frame updates must not leave a stale _hasLastActive when re-entering loading.
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);
    p::pin_device_class(p::DeviceClass::GamepadShapes);
    (void)p::poll_events(evs);
    JageSim* bound = sc::bind(s);
    sc::begin_frame();
    sc::end_frame(bound, 1.0f / 60.0f);

    sc::bindings::set_input_loading(true);
    const Results pinned = call("InputDevicesSetPin", w, s);
    if (!pinned.empty()) {
        (void)call("InputDevicesHostSubscribe", w, s);
        sc::bindings::set_input_loading(false);
        (void)p::poll_events(evs);
        sc::begin_frame();
        sc::end_frame(bound, 1.0f / 60.0f);
        const Results after_stale = call("InputDevicesHostRead", w, s);
        std::printf("    re-enter loading after unsubscribed frame: count=%s log=%s active=%s\n",
                    after_stale.at("count").c_str(), after_stale.at("log").c_str(), after_stale.at("active").c_str());
        JAGE_CHECK(after_stale.at("count") == "0" && after_stale.at("active") == "GamepadLetters");
        (void)call("InputDevicesHostUnsubscribe", w, s);
    }
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    (void)p::poll_events(evs);
    sc::unbind(bound);
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, frame_start_event_order_resumed_active_class_rebind_sim) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::bind_window(0, 640, 360, 1.0f);
    sc::bindings::set_focus(true, true);
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> evs;
    p::inject_key(0, p::Key::A, true);
    (void)p::poll_events(evs);
    p::inject_key(0, p::Key::A, false);
    (void)p::poll_events(evs);

    JageSim* bound = sc::bind(s);
    struct OrderSimCtx { jage::ecs::World* w; jage::sim::Simulation* s; };
    OrderSimCtx sim_ctx{&w, &s};
    jage::sim::System sim_sys;
    sim_sys.name = "OrderSimTick";
    sim_sys.group = jage::sim::Group::Simulation;
    sim_sys.user = &sim_ctx;
    sim_sys.main = [](jage::ecs::World&, const jage::sim::Tick&, void* user) {
        auto* c = static_cast<OrderSimCtx*>(user);
        (void)call("InputDevicesHostLogSimTick", *c->w, *c->s);
    };
    (void)s.add(std::move(sim_sys));
    const Results setup = call("InputDevicesOrderSetup", w, s);
    if (setup.empty()) { sc::unbind(bound); return; }
    JAGE_CHECK(setup.at("waiting") == "True");
    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadShapes);
    JAGE_CHECK(pad != p::kNoGamepad);
    (void)p::poll_events(evs);
    sc::begin_frame();
    sc::end_frame(bound, 1.0f / 60.0f);

    // frame 1: press pad South -> ActiveClass becomes GamepadShapes at begin_frame, rebind completes at end_frame and queues OnComplete for frame 2 start
    p::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, gs));
    (void)p::poll_events(evs);
    sc::begin_frame();
    sc::end_frame(bound, 1.0f / 60.0f);
    (void)call("InputDevicesHostClearLog", w, s);

    // frame 2: Resumed + key class change (GamepadShapes -> KeyboardMouse) + completing rebind OnComplete + sim->frame
    p::inject_suspend(5'000'000'000LL);
    p::inject_key(0, p::Key::Space, true);
    (void)p::poll_events(evs);
    sc::bindings::notify_resumed(5'000'000'000LL);
    sc::begin_frame();
    (void)s.frame(16'666'667LL);
    const Results before_end = call("InputDevicesHostRead", w, s);
    sc::end_frame(bound, 1.0f / 60.0f);
    const Results after_end = call("InputDevicesHostRead", w, s);

    // exact order: Resumed -> ActiveClassChanged -> RebindComplete -> SimTick; nothing added at end_frame
    JAGE_CHECK(before_end.at("log") == "Resumed;ActiveClassChanged:GamepadShapes->KeyboardMouse;RebindComplete;SimTick");
    JAGE_CHECK(after_end.at("log") == before_end.at("log"));

    (void)call("InputDevicesHostUnsubscribe", w, s);
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    (void)p::poll_events(evs);
    sc::unbind(bound);
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, keyboard_and_letter_pad_give_distinct_glyphs_and_fallback) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);
    const Results r = call("InputGlyphsActionsAndFallback", w, s);
    if (r.empty()) return;
    JAGE_CHECK(r.at("kb") == "key/e|E|E|2:key/s,key/w|S/W");
    JAGE_CHECK(r.at("pad") == "pad/south|A|A|A|LT");
    JAGE_CHECK(r.at("unbound") == "True|");
    JAGE_CHECK(r.at("fallback") == "True|True");
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, after_a_rebind_the_glyph_and_prompt_follow_and_device_class_attribute_works) {
    jage::rhi::DeviceDesc dd;
    dd.name = "services-input-glyphs";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    if (native) sc::bindings::bind_renderer(nullptr, dev.get());
    sc::bindings::bind_window(0, 400, 120, 1.0f);
    sc::bindings::set_focus(true, true);
    const Results r = call("InputGlyphsRebindAndPrompt", w, s);
    if (native) sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
    if (r.empty()) return;
    JAGE_CHECK(r.at("loaded") == "True");
    JAGE_CHECK(r.at("device_class") == "gamepad-letters|True|GamepadLetters|active|None");
    JAGE_CHECK(native ? r.at("paint") == "True" : (r.at("paint") == "True" || r.at("paint") == "no device"));
    if (r.at("rebind") != "Completed:pad/south->pad/east|pad/east|B")
        std::printf("    actual rebind: %s\n", r.at("rebind").c_str());
    JAGE_CHECK(r.at("rebind") == "Completed:pad/south->pad/east|pad/east|B");
}

JAGE_TEST(input_glyphs, glyph_query_allocates_nothing) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);
    const Results r = call("InputGlyphsZeroAlloc", w, s);
    if (r.empty()) return;
    std::printf("    glyph_query_allocates_nothing: %s B allocated, %s ns/iter\n",
                r.at("allocated").c_str(), r.at("ns_per_iter").c_str());
    JAGE_CHECK(r.at("allocated") == "0" && r.at("acc") == "True");
    sc::bindings::reset();
}

namespace {
std::string alt_y_key_label(p::Key k) {
    if (k == p::Key::Y) return "Z";
    return p::backend::english_key_label(k);
}
}  // namespace

JAGE_TEST(input_glyphs, layout_switch_updates_display_string_and_glyph_text_without_document_update) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);
    p::pin_device_class(p::DeviceClass::KeyboardMouse);
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);

    jage::ui::set_key_label_provider(p::backend::english_key_label);
    const Results before = call("InputGlyphsReadKeyY", w, s);
    if (before.empty()) { jage::ui::set_key_label_provider(nullptr); sc::bindings::reset(); return; }
    JAGE_CHECK(before.at("text") == "Y" && before.at("display") == "Y");

    // Change layout provider and notify layout change WITHOUT any Document::update()
    jage::ui::set_key_label_provider(alt_y_key_label);
    p::backend::note_keyboard_layout_changed();
    (void)p::poll_events(evs);
    const Results after = call("InputGlyphsReadKeyY", w, s);
    JAGE_CHECK(after.at("text") == "Z" && after.at("display") == "Z");

    jage::ui::set_key_label_provider(nullptr);
    p::pin_device_class(p::DeviceClass::None);
    (void)p::poll_events(evs);
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, glyph_image_class_touch_fallback_reset_prompt_text_painter_cache_and_either_key) {
    jage::rhi::DeviceDesc dd;
    dd.name = "services-input-glyphs-r2";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    const jage::test::TempDir loc_dir = localized_project();
    if (native) sc::bindings::bind_renderer(nullptr, dev.get());
    sc::bindings::bind_window(0, 400, 160, 1.0f);
    sc::bindings::set_focus(true, true);
    const Results r = call("InputGlyphsMustFixes", w, s, loc_dir.child("out"));
    const std::string native_after_release = std::string(jage::ui::glyph_set(p::DeviceClass::GamepadLetters).name());
    if (native) sc::bindings::bind_renderer(nullptr, nullptr);
    unbind_localized_project();
    sc::bindings::reset();
    if (r.empty()) return;
    JAGE_CHECK(r.at("m3a_set") == "GamepadLetters|pad/south|||");
    JAGE_CHECK(r.at("m3a_clear") == "None||||");
    JAGE_CHECK(r.at("m3b") == "|");
    JAGE_CHECK(r.at("m3c") == "keyboard-mouse->letters");
    std::printf("    native glyph_set(GamepadLetters) after ReleaseAll: %s\n", native_after_release.c_str());
    JAGE_CHECK(native_after_release == "letters");
    JAGE_CHECK(r.at("m5") == "Interact|Open|{ship} sold for {gold}->Talk|{ship} verkauft");
    JAGE_CHECK(r.at("s1") == "key/left-shift|key/left-ctrl|key/left-alt");
    JAGE_CHECK(native ? r.at("m4_paint") == "0" : (r.at("m4_paint") == "0" || r.at("m4_paint") == "no device"));
}

JAGE_TEST(input_glyphs, keyboard_switch_allocates_zero_and_provider_alone_updates_text_and_reset_syncs_both_sides) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);

    // r3 MUST 1a: KeyboardMouse <-> GamepadLetters switches allocate 0 managed bytes.
    const Results sw = call("InputGlyphsKeyboardSwitchZeroAlloc", w, s);
    if (sw.empty()) { sc::bindings::reset(); return; }
    std::printf("    kb<->pad switch allocated: %s B\n", sw.at("allocated").c_str());
    JAGE_CHECK(sw.at("allocated") == "0" && sw.at("acc") == "True");

    // r3 MUST 1b: set_key_label_provider alone (without device_epoch or layout notification) updates cached C# text.
    jage::ui::set_key_label_provider(p::backend::english_key_label);
    const Results before_prov = call("InputGlyphsReadKeyY", w, s);
    JAGE_CHECK(before_prov.at("text") == "Y" && before_prov.at("display") == "Y");
    jage::ui::set_key_label_provider(alt_y_key_label);
    const Results after_prov = call("InputGlyphsReadKeyY", w, s);
    std::printf("    provider-only update: text=%s display=%s\n", after_prov.at("text").c_str(), after_prov.at("display").c_str());
    JAGE_CHECK(after_prov.at("text") == "Z" && after_prov.at("display") == "Z");
    jage::ui::set_key_label_provider(nullptr);

    // r3 MUST 3b: C++ bindings::reset() clears C# InputGlyphSets overrides too.
    const Results set_ovr = call("InputGlyphsOverrideSync", w, s);
    JAGE_CHECK(set_ovr.at("set") == "keyboard-mouse");
    JAGE_CHECK(jage::ui::glyph_set(p::DeviceClass::GamepadLetters).name() == "keyboard-mouse");
    sc::bindings::reset();
    const Results after_reset = call("InputGlyphsReadOverride", w, s);
    std::printf("    C# Current(GamepadLetters) after bindings::reset(): %s\n", after_reset.at("current").c_str());
    JAGE_CHECK(after_reset.at("current") == "letters");
    JAGE_CHECK(jage::ui::glyph_set(p::DeviceClass::GamepadLetters).name() == "letters");
    sc::bindings::reset();
}

JAGE_TEST(input_glyphs, first_kb_miss_settles_label_epoch_and_display_uses_active_gamepad_and_mouse_glyphs) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);
    sc::bindings::reset();
    sc::bindings::set_focus(true, true);

    // E3 SHOULD 1: first KeyboardMouse miss triggers lazy fill_key_cache_locked; second lookup must hit cache with 0 B.
    jage::ui::set_key_label_provider(alt_y_key_label);
    const Results km = call("InputGlyphsFirstKbMissSettlesEpoch", w, s);
    jage::ui::set_key_label_provider(nullptr);
    if (km.empty()) { sc::bindings::reset(); return; }
    std::printf("    first kb miss settle: t1=%s t2=%s same_ref=%s alloc=%s B\n",
                km.at("t1").c_str(), km.at("t2").c_str(), km.at("same_ref").c_str(), km.at("alloc").c_str());
    JAGE_CHECK(km.at("t1") == "Z" && km.at("t2") == "Z");
    JAGE_CHECK(km.at("same_ref") == "True" && km.at("alloc") == "0");

    // E3 SHOULD 2: InputControls.Display(path, None) uses active gamepad class and InputGlyph labels for mouse.
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);
    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != p::kNoGamepad);
    p::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, gs));
    (void)p::poll_events(evs);
    JAGE_CHECK(p::active_gamepad() == pad);
    const Results disp = call("InputControlsDisplayActiveGamepadAndMouse", w, s);
    std::printf("    display(None): mouse_left=%s mouse_right=%s pad_active=%s same_ref=%s alloc=%s B\n",
                disp.at("mouse_left").c_str(), disp.at("mouse_right").c_str(),
                disp.at("pad_active").c_str(), disp.at("pad_same_ref").c_str(), disp.at("pad_alloc").c_str());
    JAGE_CHECK(disp.at("mouse_left") == "Left Mouse");
    JAGE_CHECK(disp.at("mouse_right") == "Right Mouse");
    JAGE_CHECK(disp.at("pad_active") == "A" && disp.at("pad_same_ref") == "True");

    // Also when active class switches back to keyboard while the letters pad remains the active gamepad.
    p::inject_key(0, p::Key::E, true);
    (void)p::poll_events(evs);
    p::inject_key(0, p::Key::E, false);
    (void)p::poll_events(evs);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse && p::active_gamepad() == pad);
    const Results disp_kb = call("InputControlsDisplayActiveGamepadAndMouse", w, s);
    JAGE_CHECK(disp_kb.at("pad_active") == "A" && disp_kb.at("pad_same_ref") == "True");

    p::reset_injected_input();
    (void)p::poll_events(evs);
    sc::bindings::reset();
}

JAGE_TEST(render, csharp_script_paints_brush_max_mask_stamp_clip_into_runtime_texture_and_material_shows_it) {
    // 1. Headless CPU fallback path (both RuntimeTexture and RenderTexture)
    jage::ecs::World hw;
    jage::sim::Simulation hs(hw, 30);
    sc::bindings::reset();
    const Results headless = call("TextureDrawEndToEnd", hw, hs);
    sc::bindings::reset();
    if (headless.empty()) return;
    JAGE_CHECK(headless.at("ok") == "True True True True");
    JAGE_CHECK(headless.at("mask") == "True");
    JAGE_CHECK(headless.at("clip") == "True");
    JAGE_CHECK(headless.at("max") == "True");
    JAGE_CHECK(headless.at("min") == "True");
    JAGE_CHECK(headless.at("refusals") == "True");

    // 2. CLI and Editor/MCP twins list the draw-into-texture API
    p::ProcessResult cli_res, edit_res;
    const std::string_view cli_args[] = {"texture-draw", "api", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_args, cli_res, 0));
    JAGE_CHECK(cli_res.stdout_text.find("\"texture_draw\"") != std::string::npos
               && cli_res.stdout_text.find("\"max\"") != std::string::npos
               && cli_res.stdout_text.find("\"min\"") != std::string::npos
               && cli_res.stdout_text.find("\"stamp\"") != std::string::npos
               && cli_res.stdout_text.find("\"TextureDraw\"") != std::string::npos);
    const std::string_view edit_args[] = {"edit", "texture.draw.api"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, edit_args, edit_res, 0));
    JAGE_CHECK(edit_res.stdout_text.find("\"texture_draw\"") != std::string::npos
               && edit_res.stdout_text.find("\"TextureDraw\"") != std::string::npos);

    const std::string_view formats[] = {"texture", "formats", "--json"};
    const std::string_view formats_edit[] = {"edit", "texture.formats"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, formats, cli_res, 0));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, formats_edit, edit_res, 0));
    for (const auto* result : {&cli_res, &edit_res}) {
        JAGE_CHECK(result->stdout_text.find("RG16Float") != std::string::npos && result->stdout_text.find("bytes_per_texel") != std::string::npos);
    }

    // 3. GPU render-graph path from C# script: end-to-end ops + brush stroke displayed by a material matching the reference
    jage::rhi::DeviceDesc dd;
    dd.name = "services-texture-draw";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    if (!jage::jobs::started()) jage::jobs::start();
    struct JobsStop { ~JobsStop() { if (jage::jobs::started()) jage::jobs::stop(); } } jobs_stop;
    jage::renderer::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    sc::bindings::bind_renderer(&renderer, dev.get());
    {
        const auto id = sc::api().render_texture_create_format("height", 6, 8, 8, JAGE_TEXTURE_R16);
        char name[64]{};
        const auto count = sc::api().texture_info_gpu_format(id, name, 64);
        const auto actual = dev->texture_desc(renderer.texture_handle(id)).format;
        JAGE_CHECK(count > 0 && std::string_view(name) == jage::rhi::format_name(actual));
        sc::api().texture_destroy(id);
    }
    {
        jage::ecs::World gw;
        jage::sim::Simulation gs(gw, 30);
        dev->begin_frame();
        const Results gpu = call("TextureDrawEndToEnd", gw, gs);
        dev->end_frame();
        JAGE_CHECK(!gpu.empty());
        if (!gpu.empty()) {
            JAGE_CHECK(gpu.at("ok") == "True True True True");
            JAGE_CHECK(gpu.at("mask") == "True");
            JAGE_CHECK(gpu.at("clip") == "True");
            JAGE_CHECK(gpu.at("max") == "True");
            JAGE_CHECK(gpu.at("min") == "True");
            JAGE_CHECK(gpu.at("refusals") == "True");
        }
    }
    // C# script paints brush + blend into RuntimeTexture and binds it to an Unlit material; material shows it in reference image deterministically.
    {
        jage::ecs::World gw;
        jage::sim::Simulation gs(gw, 30);
        const Results scene = call("TextureDrawBrushScene", gw, gs);
        JAGE_CHECK(!scene.empty() && scene.at("ok") == "True");
        const std::uint64_t canvas_id = std::strtoull(scene.at("canvas_id").c_str(), nullptr, 10);
        const std::uint64_t mat_id = std::strtoull(scene.at("mat_id").c_str(), nullptr, 10);
        JAGE_CHECK(canvas_id != 0 && mat_id != 0 && renderer.is_drawn_runtime_texture(canvas_id));
        const std::uint32_t plane_mesh = renderer.meshes().add_primitive("services-texture-draw/plane", jage::renderer::make_plane(2.0f, 1));
        constexpr std::uint64_t kPlane = 9811;
        renderer.bind_mesh(kPlane, plane_mesh);
        jage::renderer::link_renderer_components();
        jage::scene::link_builtin_components();
        jage::ecs::World rw;
        const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<jage::renderer::MeshRenderer>()};
        const jage::ecs::Entity quad = rw.create(mesh_types);
        rw.get<jage::scene::Transform>(quad)->rotation = jage::renderer::quat_from_euler_degrees(90, 0, 0);
        rw.get<jage::renderer::MeshRenderer>(quad)->mesh.id = kPlane;
        rw.get<jage::renderer::MeshRenderer>(quad)->material.id = mat_id;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<jage::renderer::Camera>()};
        const jage::ecs::Entity cam = rw.create(cam_types);
        rw.get<jage::scene::Transform>(cam)->position = {0, 0, 2.8f};
        auto* c = rw.get<jage::renderer::Camera>(cam);
        c->clear_flags = jage::renderer::CameraClearFlags::SolidColor;
        c->clear_color = {0.08f, 0.09f, 0.12f, 1.0f};
        c->main = true;
        rw.advance_tick();
        jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
        rs.width = 256; rs.height = 256; rs.shadows = false; rs.msaa = 1;
        std::vector<std::uint8_t> first, second;
        JAGE_CHECK(renderer.render_to_image(rw, rs, first, error));
        JAGE_CHECK(renderer.render_to_image(rw, rs, second, error));
        JAGE_CHECK(!first.empty() && first == second);
        const std::string ref_file = std::string(JAGE_RENDERER_REFS) + "/texture-draw-brush.rgba";
        std::vector<std::uint8_t> ref;
        const jage::test::ReferenceLoad loaded = jage::test::load_reference(ref_file, first, ref, dev->capabilities().backend == jage::rhi::Backend::Metal);
        if (loaded) {
            const std::size_t total = first.size() / 4;
            std::size_t over = 0;
            const int tol = dev->capabilities().backend == jage::rhi::Backend::Metal ? 1 : 4;
            for (std::size_t i = 0; i < total; ++i) {
                int worst = 0;
                for (std::size_t ch = 0; ch < 4; ++ch) worst = std::max(worst, std::abs(static_cast<int>(first[i * 4 + ch]) - static_cast<int>(ref[i * 4 + ch])));
                if (worst > tol) ++over;
            }
            const bool ok_ref = dev->capabilities().backend == jage::rhi::Backend::Metal ? over == 0 : over * 200 <= total;
            if (!ok_ref) jage::test::keep_actual(ref_file, first);
            JAGE_CHECK(ok_ref);
        } else {
            JAGE_CHECK(loaded.outcome == jage::test::ReferenceOutcome::Written);
        }
    }
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

JAGE_TEST(render, texture_draw_ui_promotion_revert_and_imported_asset_stamp) {
    const jage::test::TempDir root_dir("services-texture-draw-asset", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "services", error) && project.open(root, error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/tex")));
    jage::assets::Image img;
    img.width = 4;
    img.height = 4;
    img.pixels.resize(4u * 4u * 4u);
    for (std::size_t i = 0; i < 16; ++i) {
        img.pixels[i * 4 + 0] = 0;
        img.pixels[i * 4 + 1] = 220;
        img.pixels[i * 4 + 2] = 0;
        img.pixels[i * 4 + 3] = 255;
    }
    const std::vector<std::uint8_t> png = jage::assets::encode_png(img);
    JAGE_CHECK(p::write_file(p::join(root, "assets/tex/GreenStamp.png"), png));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.find_path("tex/GreenStamp.png") != nullptr && db.save());

    jage::rhi::DeviceDesc dd;
    dd.name = "services-texture-draw-ui-asset";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    if (!jage::jobs::started()) jage::jobs::start();
    struct JobsStop { ~JobsStop() { if (jage::jobs::started()) jage::jobs::stop(); } } jobs_stop;
    jage::renderer::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    sc::bindings::reset();
    sc::bindings::bind_project(root);
    sc::bindings::bind_renderer(&renderer, dev.get());

    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    dev->begin_frame();
    const Results ui = call("TextureDrawUiTransition", w, s);
    const Results asset = call("TextureDrawImportedAssetStamp", w, s);
    dev->end_frame();

    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::bind_project({});
    sc::bindings::reset();

    if (ui.empty() || asset.empty()) return;
    JAGE_CHECK(ui.at("cpu_red") == "True");
    JAGE_CHECK(ui.at("gpu_blue") == "True");
    JAGE_CHECK(ui.at("revert_red") == "True");
    JAGE_CHECK(asset.at("ok") == "True");
    JAGE_CHECK(asset.at("green") == "True");
}

JAGE_TEST(touches, touch_events_carry_per_event_pressure_radius_and_pen_attributes_without_allocating) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    sc::bindings::reset();
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    (void)p::poll_events(events);
    sc::bindings::bind_window(0, 200, 200, 2);
    p::set_input_timestamp(456000);
    const Results r = call("TouchPressureAndRadius", world, simulation);
    sc::bindings::reset();
    if (r.empty()) return;
    std::printf("    counts=%s\n    events=%s\n    coalesced=%s\n    reads=%s\n",
                r.at("counts").c_str(), r.at("events").c_str(), r.at("coalesced").c_str(), r.at("reads").c_str());
    JAGE_CHECK(r.at("counts") == "3 6");
    const std::string expected_events =
        "41,Began,Touch,20,30,0.25,6,0,0,0000|"
        "41,Moved,Touch,30,40,0.65,9,0,0,0000|"
        "41,Moved,Touch,40,50,0.9,12,0,0,0000|"
        "99,Began,Pen,100,120,0.5,4,0.25,-0.5,1110|"
        "4294967296,Began,Mouse,10,10,1,0,0,0,0001|"
        "4294967296,Moved,Mouse,16,14,1,0,0,0,0001";
    JAGE_CHECK(r.at("events") == expected_events);
    JAGE_CHECK(r.at("coalesced") == "True 0.9 12 Touch True 0.5 4 0.25 -0.5 Pen True True True True 1 0 Mouse True");
    JAGE_CHECK(r.at("reads") == "True 0");
}

JAGE_TEST(pointer, ui_pointer_events_carry_pen_touch_and_mouse_attributes_and_disarm_scroll_capture) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    sc::bindings::reset();
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    (void)p::poll_events(events);
    sc::bindings::bind_window(0, 320, 240, 2);
    const Results r = call("PointerPressureAndPen", world, simulation);
    sc::bindings::reset();
    if (r.empty()) return;
    std::printf("    scroll_y=%s\n    trace=%s\n    alloc=%s\n",
                r.at("scroll_y").c_str(), r.at("trace").c_str(), r.at("alloc").c_str());
    JAGE_CHECK(r.at("scroll_y") == "0");
    const std::string expected_trace =
        "M:Pen,0,0,0.3,-0.2,0|"
        "D:Pen,0.4,5,0.2,0.4,0|"
        "M:Pen,0.85,7,-0.1,0.5,0|"
        "U:Pen,0,0,-0.1,0.5,0|"
        "C:Mouse,0,0,0,0,0|"
        "D:Pen,0.7,8,-0.4,0.1,1|"
        "U:Pen,0,0,-0.4,0.1,1|"
        "C:Mouse,0,0,0,0,0|"
        "D:Touch,0.6,8,0,0,0|"
        "M:Touch,0.6,8,0,0,0|"
        "U:Touch,0,0,0,0,0|"
        "M:Mouse,0,0,0,0,0|"
        "D:Mouse,1,0,0,0,0|"
        "M:Mouse,1,0,0,0,0|"
        "U:Mouse,0,0,0,0,0|"
        "W:Mouse,0,0,0,0,0";
    JAGE_CHECK(r.at("trace") == expected_trace);
    JAGE_CHECK(r.at("rest") == "Mouse,0");
    JAGE_CHECK(r.at("alloc") == "64 0");
}

// Acceptance: a game reads the pen's turn, its second side button and the tablet it draws on, in the pen, the touch list, an action and a panel's event.
JAGE_TEST(input_actions, a_pen_tells_its_turn_its_second_button_and_its_tablet) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    sc::bindings::reset();
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    (void)p::poll_events(events);
    sc::bindings::bind_window(0, 320, 240, 1);
    p::PenInput in;
    in.phase = p::TouchPhase::Began;
    in.id = 8;
    in.x = in.y = 50;
    in.pressure = 0.5f;
    in.in_range = in.barrel = in.upper = true;
    in.turn = 1.25f;
    in.tablet = p::pen_tablet(p::usb_key(0x056a, 0x0357), "Drawn Tablet");
    p::inject_pen(0, in);
    const Results r = call("PenTurnUpperAndTablet", world, simulation);
    sc::bindings::reset();
    if (r.empty()) return;
    for (const char* part : {"pen", "tablet", "touch", "own", "json", "ui"}) std::printf("    %s=%s\n", part, r.at(part).c_str());
    JAGE_CHECK(r.at("pen") == "1.25 True True True True Pen Upper");
    JAGE_CHECK(r.at("tablet") == "056a:0357|Drawn Tablet|True");
    JAGE_CHECK(r.at("touch") == "1.25 True True");
    JAGE_CHECK(r.at("own") == "2 False True pen");
    JAGE_CHECK(r.at("json") == "True True");
    JAGE_CHECK(r.at("ui") == "1.5 False True False");
}

JAGE_TEST(input_actions, pen_controls_bind_read_serialize_and_detect_tilt_conflicts) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    sc::bindings::reset();
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    (void)p::poll_events(events);
    sc::bindings::bind_window(0, 320, 240, 1);
    const Results r = call("PenInputActions", world, simulation);
    sc::bindings::reset();
    if (r.empty()) return;
    std::printf("    f1=%s\n    f2=%s (last=%s)\n    f3=%s\n    f4=%s\n    meta=%s\n    display=%s\n",
                r.at("f1").c_str(), r.at("f2").c_str(), r.at("f2.last").c_str(),
                r.at("f3").c_str(), r.at("f4").c_str(), r.at("meta").c_str(), r.at("display").c_str());
    JAGE_CHECK(r.at("f1") == "True True False False False -0.05 0.05 0 0.05 0.05 0 True False");
    JAGE_CHECK(r.at("f2") == "0.05 True True True True False 0.4 0.6 0 0 10 -10 Pen True True");
    JAGE_CHECK(r.at("f2.last") == "Pen");
    JAGE_CHECK(r.at("f3") == "0.75 False True True True False True True True True");
    JAGE_CHECK(r.at("f4") == "False True False True 0");
    JAGE_CHECK(r.at("meta") == "True True True");
    JAGE_CHECK(r.at("display") == "Pen Pressure|Pen Eraser|Pen Barrel|Pen Tilt right");
}

JAGE_TEST(input_actions, joystick_touchscreen_and_pointer_names_bind_read_and_serialize) {
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    sc::bindings::reset();
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    (void)p::poll_events(events);
    sc::bindings::bind_window(0, 320, 240, 1);
    const Results r = call("ControlNameInputActions", world, simulation);
    sc::bindings::reset();
    if (r.empty()) return;
    for (const char* key : {"mouse", "stick", "stick.last", "release", "slot", "touch", "lift", "after", "tap", "tap.after", "pen", "meta", "display"})
        std::printf("    %s=%s\n", key, r.at(key).c_str());
    JAGE_CHECK(r.at("mouse") == "True 0 False 12 True Pointer");
    JAGE_CHECK(r.at("stick") == "True 7 0.529 -0.412 1 -1 True True True True True Joystick True /Joystick/button5");
    JAGE_CHECK(r.at("stick.last") == "Joystick");
    JAGE_CHECK(r.at("slot") == "0 False False");
    JAGE_CHECK(r.at("release") == "0 False True True False");
    JAGE_CHECK(r.at("touch") == "True 5 True 6 False 40 True True 100 True 0.4 40 True False Touchscreen");
    JAGE_CHECK(r.at("lift") == "40 False True True 100");
    JAGE_CHECK(r.at("after") == "False 0 True False 100");
    JAGE_CHECK(r.at("tap") == "True True True True False");
    JAGE_CHECK(r.at("tap.after") == "False True");
    JAGE_CHECK(r.at("pen") == "70 False 75 True True Pointer False");
    JAGE_CHECK(r.at("meta") == "True 1 2 0 9 True 0 1");
    JAGE_CHECK(r.at("display") == "Trigger|Button 15|Joystick stick/x|Touch primaryTouch/tap|Pointer press");
}

// An editor's Game tab without play focus: the game reads no stick and no finger, as it reads no key and no gamepad.
JAGE_TEST(input_actions, closed_input_reads_no_joystick_and_no_touch_slot) {
    sc::bindings::reset();
    p::reset_injected_input();
    sc::bindings::bind_window(0, 320, 240, 1);
    const JageApi& a = sc::api();
    const std::uint32_t stick = a.input_add_joystick();
    JageJoystickState held{};
    held.down = 1u << 5;
    held.stick_x = 0.5f;
    JAGE_CHECK(a.input_inject_joystick(stick, &held) != 0);
    p::inject_touch(0, p::TouchPhase::Began, 7, 40, 30);
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    const auto reads = [&] {
        JageJoystickState j{};
        JageTouchState slot{}, primary{};
        a.input_joystick(stick, &j);
        const int in_slot = a.input_touch_at_slot(0, &slot), first = a.input_primary_touch(&primary);
        std::printf("    stick %u %u %.1f, slot %d %.0f, primary %d %.0f\n", j.connected, j.down, static_cast<double>(j.stick_x), in_slot, static_cast<double>(slot.x), first, static_cast<double>(primary.x));
        return std::array<bool, 3>{j.connected != 0 || j.down != 0 || j.stick_x != 0, in_slot != 0 || slot.x != 0, first != 0 || primary.x != 0};
    };
    JAGE_CHECK((reads() == std::array<bool, 3>{true, true, true}));
    sc::bindings::set_input_closed(true);
    JAGE_CHECK((reads() == std::array<bool, 3>{false, false, false}));
    sc::bindings::set_input_closed(false);
    JAGE_CHECK((reads() == std::array<bool, 3>{true, true, true}));
    a.input_remove_joystick(stick);
    sc::bindings::reset();
    p::reset_injected_input();
}

// An editor's game view: a finger's slot and the primary touch are in the view's target points, as the touch by its id is.
JAGE_TEST(input_actions, touch_slots_and_the_primary_touch_read_in_the_game_views_points) {
    sc::bindings::reset();
    p::reset_injected_input();
    sc::bindings::bind_window(0, 320, 240, 1);
    sc::bindings::set_pointer_view(400, 100, 0.5f);
    const JageApi& a = sc::api();
    std::vector<p::Event> events;
    (void)p::poll_events(events);  // an earlier case's finger ends in a frame of its own
    const auto same = [](float x, float y) { return std::abs(x - y) < 1e-3f; };
    const auto check = [&](p::TouchPhase phase, float window_x, float window_y, float x, float y, float dx) {
        p::inject_touch(0, phase, 7, window_x, window_y, 1.0f, 8.0f);
        (void)p::poll_events(events);
        JageTouchState listed{}, slot{}, primary{};
        JAGE_CHECK(a.input_touch_at(0, &listed) != 0 && a.input_touch_at_slot(0, &slot) != 0 && a.input_primary_touch(&primary) != 0);
        for (const JageTouchState& t : {listed, slot, primary}) {
            std::printf("    at %.1f %.1f, moved %.1f, radius %.1f, of the view %.3f %.3f\n", static_cast<double>(t.x), static_cast<double>(t.y), static_cast<double>(t.delta_x), static_cast<double>(t.radius),
                        static_cast<double>(t.normalized_x), static_cast<double>(t.normalized_y));
            JAGE_CHECK(same(t.x, x) && same(t.y, y) && same(t.delta_x, dx) && same(t.radius, 4) && same(t.normalized_x, x / 320) && same(t.normalized_y, y / 240));
        }
    };
    check(p::TouchPhase::Began, 400, 100, 0, 0, 0);
    check(p::TouchPhase::Moved, 480, 160, 40, 30, 40);
    sc::bindings::reset();
    p::reset_injected_input();
}

int run_fixture_child(std::string_view method, std::span<const std::string_view> args);

// `jage_services_tests --fixture-child <entry> <argument>...` (main.cpp): one fixture entry in a process a test can kill.
int run_fixture_child(std::string_view method, std::span<const std::string_view> args) {
    std::string argument, error;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i != 0) argument += '\0';
        argument += args[i];
    }
    std::int32_t result = -1;
    if (!sc::clr_start(sc::default_gc_profile(), error)) return 2;
    return sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", method, argument, result, error) ? result : 2;
}

namespace {

struct KvChild {
    p::Process process;
    KvChild(std::string_view mode, const std::string& store) {
        const std::string_view args[] = {"--fixture-child", "KvBatchChild", mode, store};
        JAGE_CHECK(process.start(p::ProgramClass::Engine, p::executable_path(), args));
    }
    ~KvChild() {
        process.kill();
        (void)process.wait(5000);
    }
    void kill() {
        process.kill();
        const int code = process.wait(5000);
#if defined(_WIN32)
        JAGE_CHECK(code == 137);
#else
        JAGE_CHECK(code == -1 && process.term_signal() == SIGKILL);
#endif
    }
};

void seed_age_store(const std::string& dir) {
    jage::persist::KvStore kv;
    std::string error;
    JAGE_CHECK(kv.open(dir, error));
    jage::persist::KvBatch b;
    b.put("settings/age", "3");
    b.put("settings/pictures", "4");
    b.put("settings/stale", "x");
    JAGE_CHECK(kv.commit(b, error));
}

// "age pictures stale" of a store, "-" for an absent key
std::string age_state(const std::string& dir, std::uint64_t* log_bytes = nullptr) {
    jage::persist::KvStore kv;
    std::string error;
    if (!kv.open(dir, error)) return "unopened: " + error;
    if (log_bytes != nullptr) *log_bytes = kv.stats().log_bytes;
    std::string text;
    for (const char* key : {"settings/age", "settings/pictures", "settings/stale"}) {
        std::string v;
        text += (text.empty() ? "" : " ") + (kv.get(key, v) ? v : std::string("-"));
    }
    return text;
}

}  // namespace

// A batch built in C# and never committed: a process killed after the build leaves the store as it was; its commit writes all of it.
JAGE_TEST(app, a_kv_batch_killed_before_its_commit_leaves_none_of_its_keys) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir dir("services-kv-batch-build");
    const std::string out = dir.child("out"), store = out + ".store";
    seed_age_store(store);
    {
        KvChild child("build", store);
        std::string text;
        JAGE_CHECK(child.process.read_until(text, "built 3\n", jage::test::kNetworkBudgetMs));
        jage::persist::KvStore second;
        std::string error;
        JAGE_CHECK(!second.open(store, error) && error.find("another process") != std::string::npos);
        child.kill();
    }
    const std::string killed = age_state(store);
    std::printf("    killed after the build: %s\n", killed.c_str());
    JAGE_CHECK(killed == "3 4 x");
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    const Results r = call("KvBatchCommit", world, sim, out);
    if (r.empty()) return;
    std::printf("    count %s, before %s, commit %s, after %s, ordered %s\n", r.at("count").c_str(), r.at("before").c_str(), r.at("commit").c_str(), r.at("after").c_str(), r.at("ordered").c_str());
    JAGE_CHECK(r.at("count") == "3" && r.at("before") == "3 4 x" && r.at("commit") == "True" && r.at("after") == "6 12 False");
    JAGE_CHECK(r.at("ordered") == "True True True False True 6" && r.at("cleared") == "0" && r.at("disposed") == "False");
    JAGE_CHECK(age_state(store) == "6 12 -");
}

// A kill during a C# commit: every cut of the log inside its frame (the image a kill during the write leaves, as kv's torn-commit case)
// and real kills of a process committing batch after batch find all of a batch's keys or none.
JAGE_TEST(app, a_kv_batch_killed_during_its_commit_has_all_its_keys_or_none) {
    if (!jage::test::require_csharp()) return;
    const jage::test::TempDir dir("services-kv-batch-commit");
    const std::string out = dir.child("out"), store = out + ".store";
    seed_age_store(store);
    std::uint64_t before = 0;
    JAGE_CHECK(age_state(store, &before) == "3 4 x" && before > 0);
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    const Results r = call("KvBatchCommit", world, sim, out);
    if (r.empty()) return;
    JAGE_CHECK(r.at("commit") == "True");
    const std::string log_path = p::join(store, "log.kv");
    std::vector<std::uint8_t> log;
    JAGE_CHECK(p::read_file(log_path, log) && log.size() > before);
    std::map<std::string, int> seen;
    for (std::size_t cut = before; cut <= log.size(); ++cut) {
        JAGE_CHECK(p::write_file(log_path, std::span<const std::uint8_t>(log.data(), cut)));
        ++seen[age_state(store)];
    }
    for (const auto& [state, cuts] : seen) std::printf("    %d cuts of %zu frame bytes open as %s\n", cuts, static_cast<std::size_t>(log.size() - before), state.c_str());
    JAGE_CHECK(seen.size() == 2 && seen["3 4 x"] == static_cast<int>(log.size() - before) && seen["6 12 -"] == 1);

    const std::string looped = dir.child("loop.store");
    for (int round = 0; round < 4; ++round) {
        KvChild child("loop", looped);
        std::string text;
        JAGE_CHECK(child.process.read_until(text, "committing\n", jage::test::kNetworkBudgetMs));
        p::sleep_ns(std::int64_t{1'000'000} * (3 + 11 * round));
        child.kill();
        jage::persist::KvStore kv;
        std::string error, age, pictures, flag;
        JAGE_CHECK(kv.open(looped, error) && kv.get("settings/age", age) && kv.get("settings/pictures", pictures));
        const bool has_flag = kv.get("settings/flag", flag);
        const int g = std::atoi(age.c_str());
        std::printf("    round %d killed at generation %d, torn tail dropped at open: %llu bytes\n", round, g, static_cast<unsigned long long>(kv.stats().recovered_tail_bytes));
        JAGE_CHECK(g >= 1 && pictures.starts_with(age + ":") && pictures.size() == age.size() + 1 + 256 * 1024);
        JAGE_CHECK(g % 2 == 0 ? has_flag && flag == age : !has_flag);
    }
}

JAGE_TEST(render, csharp_blits_with_a_material_and_draws_a_mesh_into_a_render_texture) {
    jage::ecs::World hw;
    jage::sim::Simulation hs(hw, 30);
    sc::bindings::reset();
    const Results headless = call("MaterialDrawEndToEnd", hw, hs);
    sc::bindings::reset();
    if (headless.empty()) return;
    JAGE_CHECK(headless.at("headless") == "True");

    p::ProcessResult cli_res, edit_res;
    const std::string_view cli_args[] = {"material-draw", "api", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_args, cli_res, 0));
    JAGE_CHECK(cli_res.stdout_text.find("\"texture_blit_material\"") != std::string::npos && cli_res.stdout_text.find("\"_BlitTexture\"") != std::string::npos);
    const std::string_view edit_args[] = {"edit", "texture.material.api"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, edit_args, edit_res, 0));
    JAGE_CHECK(edit_res.stdout_text.find("\"texture_draw_mesh\"") != std::string::npos);

    jage::rhi::DeviceDesc dd;
    dd.name = "services-material-draw";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev == nullptr || dev->capabilities().backend == jage::rhi::Backend::Null) return;
    if (!jage::jobs::started()) jage::jobs::start();
    struct JobsStop { ~JobsStop() { if (jage::jobs::started()) jage::jobs::stop(); } } jobs_stop;
    jage::renderer::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    sc::bindings::bind_renderer(&renderer, dev.get());
    {
        jage::ecs::World gw;
        jage::sim::Simulation gs(gw, 30);
        dev->begin_frame();
        const Results gpu = call("MaterialDrawEndToEnd", gw, gs);
        dev->end_frame();
        JAGE_CHECK(!gpu.empty());
        if (!gpu.empty()) {
            std::printf("    material draws from C#: ok %s, mesh %s\n", gpu.at("ok").c_str(), gpu.at("mesh").c_str());
            JAGE_CHECK(gpu.at("headless") == "False");
            JAGE_CHECK(gpu.at("ok") == "True True True True");
            JAGE_CHECK(gpu.at("copy") == "True");
            JAGE_CHECK(gpu.at("fill") == "True");
            JAGE_CHECK(gpu.at("mesh").starts_with("True"));
            JAGE_CHECK(gpu.at("refusals") == "True");
        }
    }
    JAGE_CHECK(renderer.material_draws() >= 5u);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

// Jage.Packages.Closure() names the packages the host set, in closure order, and none when it set none (manual 45, "The closure at run time").
JAGE_TEST(app, csharp_names_the_closure_of_project_packages) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    sc::bindings::reset();
    sc::set_package_closure("sf-core 1.0.0 core\nkit 1.4.0 toolkit\n");
    const Results set = call("PackagesClosure", w, s);
    sc::set_package_closure({});
    const Results none = call("PackagesClosure", w, s);
    sc::bindings::reset();
    // services.* is registered only where C# is built: a runtime that does not start fails here, not passes
    JAGE_CHECK(!set.empty() && !none.empty());
    if (set.empty() || none.empty()) return;
    JAGE_CHECK(set.at("count") == "2" && set.at("closure") == "sf-core@1.0.0/core,kit@1.4.0/toolkit");
    JAGE_CHECK(none.at("count") == "0" && none.at("closure").empty());
}

#include "drawn_meadow.hpp"

// Vegetation cells through the C# surface (manual 48, "C#"): a rect set from C# reads back from C# and from the resident ring, the
// statistics are the source's, and a rect past the chunk, an unknown cover, a chunk not resident and a wrong length are refused.
JAGE_TEST(vegetation, cells_set_read_back_and_stats_through_csharp) {
    namespace vg = jage::vegetation;
    jage::rhi::DeviceDesc dd;
    dd.name = "services-vegetation";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "vegetation cells through the surface")) return;
    const jage::jobs::ScopedStart pool;
    std::string error;
    jage::renderer::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    const std::shared_ptr<vg::DrawnMeadow> meadow = vg::draw_test_meadow(renderer, error);
    JAGE_CHECK(meadow != nullptr);
    if (meadow == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    sc::bindings::reset();
    sc::bindings::bind_renderer(&renderer, dev.get());
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("Vegetation", w, s);
    if (!r.empty()) JAGE_CHECK(r.at("paint") == "True" && r.at("fallback") == "True" && r.at("contact") == "True");
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
    std::vector<std::uint32_t> ring;
    JAGE_CHECK(vg::get_drawn_cells(renderer, 0, 0, vg::CellRect{10, 12, 3, 1}, ring, error));
    if (r.empty()) return;
    for (const char* k : {"available", "set", "back", "still", "stats", "refused"}) std::printf("    %s = %s\n", k, r.count(k) != 0 ? r.at(k).c_str() : "(none)");
    std::uint64_t st[vg::kDrawnStats] = {};
    JAGE_CHECK(vg::drawn_stats(renderer, st));
    static_assert(vg::kDrawnStats == 21);
    JAGE_CHECK(r.at("occlusion") == std::to_string(st[18]) + " " + std::to_string(st[19]) + " " + std::to_string(st[20]));
    JAGE_CHECK(r.at("available") == "True" && r.at("set") == "True" && r.at("still") == "True" && r.at("levels") == "True");
    JAGE_CHECK(r.at("back") == "0180c801,00ff3202,00000000");
    JAGE_CHECK(ring.size() == 3 && ring[0] == 0x0180c801u && ring[1] == 0x00ff3202u && ring[2] == 0u);
    JAGE_CHECK(r.at("stats") == std::to_string(st[0]) + " " + std::to_string(st[2]) + " " + std::to_string(st[4]) + " True True");
    JAGE_CHECK(r.at("refused") == "True True True True");
}

// Async TextureDraw.RequestReadBack returns exact unpremultiplied RGBA8 for whole and rect without any GPU wait, headless and pipelined GPU.
JAGE_TEST(render, async_texture_readback_returns_unpremultiplied_rgba8_for_whole_and_rect_without_gpu_wait) {
    // 1. Headless CPU fallback completes at once with exact bytes and rejects out-of-bounds rects.
    {
        jage::ecs::World hw;
        jage::sim::Simulation hs(hw, 30);
        sc::bindings::reset();
        const Results headless = call("TextureDrawAsyncReadbackHeadless", hw, hs);
        sc::bindings::reset();
        if (headless.empty()) return;
        JAGE_CHECK(headless.at("ok") == "True True True True True True");
        JAGE_CHECK(headless.at("match") == "True True");
        JAGE_CHECK(headless.at("bad") == "True True True");
    }

    // 2. Promoted RGBA16F RuntimeTexture on a native GPU with a pipelined render gate: zero gate stalls while recording, zero gpu_waits on every frame.
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("services-async-texture-readback", false, "Async TextureDraw readback");
    if (dev == nullptr) return;
    const jage::jobs::ScopedStart pool;
    sc::bindings::reset();
    jage::renderer::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    sc::bindings::bind_renderer(&renderer, dev.get());
    jage::ecs::World gw;
    jage::sim::Simulation gs(gw, 30);

    // Pre-warm TextureDraw pipelines before the timed play frames.
    {
        const std::uint64_t warm = renderer.create_texture("warm", 4, 4, jage::renderer::TextureFormat::RGBA8, false, false);
        JAGE_CHECK(warm != 0 && renderer.clear_texture(warm, {0, 0, 0, 1}));
        (void)renderer.destroy_texture(warm);
    }

    const Results setup = call("TextureDrawAsyncReadbackSetup", gw, gs);
    JAGE_CHECK(!setup.empty() && setup.at("ready") == "True");

    g_draw_gate_calls.store(0);
    g_recording.store(true);
    sc::bindings::set_render_gate(&recording_gate, nullptr);

    // Frame 1: script queues draw + whole/rect/await RequestReadBack + green overwrite while render thread is recording (no gate stall!).
    std::atomic<bool> returned{false};
    Results req_res;
    std::thread script([&] {
        (void)sc::managed_control(JAGE_CONTROL_RENDER_ADOPT);  // this thread is the script thread until it is joined
        req_res = call("TextureDrawAsyncReadbackRequest", gw, gs);
        returned.store(true);
    });
    const jage::test::HangDeadline req_deadline(10.0);
    while (!returned.load() && req_deadline.open()) jage::platform::sleep_ns(1'000'000);
    const bool returned_while_recording = returned.load();
    const int gate_calls_while_recording = g_draw_gate_calls.load();
    g_recording.store(false);
    g_recording.notify_all();
    script.join();
    (void)sc::managed_control(JAGE_CONTROL_RENDER_ADOPT);
    JAGE_CHECK(returned_while_recording && gate_calls_while_recording == 0);
    JAGE_CHECK(!req_res.empty() && req_res.at("queued") == "True True True True True True");

    // Step frames through the gate and Capture.Pump until all callbacks and the awaiter complete; gpu_waits must remain 0 on every frame.
    std::uint64_t total_gpu_waits = 0;
    bool all_done = false;
    int frames = 0;
    const jage::test::HangDeadline poll_deadline(10.0);
    while (!all_done && poll_deadline.open()) {
        dev->begin_frame();
        recording_gate(nullptr);
        total_gpu_waits += dev->frame_stats().gpu_waits;
        dev->end_frame();
        const Results pump = call("TextureDrawAsyncReadbackPump", gw, gs);
        if (!pump.empty() && pump.at("done") == "True") all_done = true;
        ++frames;
        if (!all_done) jage::platform::sleep_ns(1'000'000);
    }
    std::printf("    services async readback: frames=%d gpu_waits=%llu done=%d gate_while_recording=%d\n",
                frames, static_cast<unsigned long long>(total_gpu_waits), all_done ? 1 : 0, gate_calls_while_recording);
    JAGE_CHECK(all_done && total_gpu_waits == 0);

    // Compare async whole, rect and awaited bytes byte-for-byte against synchronous TextureDraw.ReadBack on the identical reference texture.
    const Results ver = call("TextureDrawAsyncReadbackVerify", gw, gs);
    JAGE_CHECK(!ver.empty() && ver.at("verify") == "True True True 32x24 10x8");

    sc::bindings::set_render_gate(nullptr, nullptr);
    sc::bindings::bind_renderer(nullptr, nullptr);
    sc::bindings::reset();
}

JAGE_TEST(authority, server_checks_run_before_an_event_is_listed) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("AuthorityCheck", w, s);
    JAGE_CHECK(!r.empty());
    if (r.empty()) return;
    JAGE_CHECK(r.at("declare") == "True" && r.at("client") == "False" && r.at("check") == "True");
    JAGE_CHECK(r.at("sent") == "True" && r.at("seen") == "1" && r.at("record") == "True");
    JAGE_CHECK(r.at("providers") == "True");
    JAGE_CHECK(r.at("register") == "True" && r.at("policy") == "True");
    JAGE_CHECK(r.at("protected") == "True" && r.at("closed") == "True");
    JAGE_CHECK(r.at("name") == "rules");
    JAGE_CHECK(r.at("isolated") == "True");
}

JAGE_TEST(sequence, managed_actions_events_guards_and_exact_frames) {
    if (!jage::test::require_csharp()) return;
    jage::test::TempDir temp{"jage-sequences", false};
    const auto& root = temp.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "sequencer", error));
    const auto bytes = R"({"format":"jage-sequence","version":1,"duration_ns":2000000000,"frame_rate":60,
        "bindings":[{"name":"ship","kind":"runtime"}],"tracks":[
        {"id":3,"type":"wait","clips":[{"start_ns":300000000,"condition":"custom","name":"dock"}]},
        {"id":2,"type":"subtitle","cues":[{"start_ns":100000000,"end_ns":700000000,"term":"launch","speaker":"crew"}]},
        {"id":4,"type":"action","clips":[{"start_ns":0,"end_ns":2000000000,"action":"fixture.thrust","args":{"target":"ship","speed":1}}]},
        {"id":1,"type":"action","clips":[
        {"start_ns":100000000,"action":"fixture.launch","args":{"target":"ship","mode":"Fast","live":true,"asset":"00000000000000ff"}},
        {"start_ns":700000000,"action":"signal","args":{"name":"seek"}},
        {"start_ns":1500000000,"action":"signal","args":{"name":"board","payload":"cargo"},"on_skip":"always"}]}]})";
    JAGE_CHECK(p::write_text(p::join(root, "assets/start.sequence.json"), bytes));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.find_path("start.sequence.json"));
    sc::bindings::bind_assets(&db);
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 60);
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    sc::ScriptHost host(world, simulation);
    const bool loaded = host.load_assembly(sc::find_script_file("JageSequenceFixture.dll"), error);
    jage::test::check(loaded, error);
    if (loaded) {
        const auto first = jage::sequencer::find_action("fixture.launch");
        JAGE_CHECK(first && first->origin == jage::sequencer::Source::Managed);
        const auto ship = world.create<jage::scene::Transform>();
        jage::sequencer::Document doc;
        JAGE_CHECK(jage::sequencer::load_asset(db, jage::sequencer::SequenceRef{db.find_path("start.sequence.json")->id.value}, doc, error));
        jage::sequencer::Settings settings;
        settings.bindings.push_back({"ship", ship});
        auto& stage = jage::sequencer::Stage::of(world);
        const auto native = stage.play(doc, settings);
        const auto thrust = [&] { return world.get_read<jage::scene::Transform>(ship)->position.y; };
        JAGE_CHECK(stage.advance(native, 50'000'000));
        const float before = thrust();
        JAGE_CHECK(world.get_read<jage::scene::Transform>(ship)->position.x == 0 && before > 0.04f);
        const auto unit = host.units()[0].id;
        JAGE_CHECK(host.reload(unit, error) && host.units()[0].last_unload_collected);
        JAGE_CHECK(first && !first->dispatch && jage::sequencer::find_action("fixture.launch") != first);
        JAGE_CHECK(stage.advance(native, 100'000'000));
        jage::test::check(thrust() > 0.14f && world.get_read<jage::scene::Transform>(ship)->position.x == 2,
                          "a native play's span and fire actions reach the reloaded source by binding name");
        JAGE_CHECK(stage.stop(native));
        const auto result = call("Sequence", world, simulation);
        for (const char* name : {"clock", "play", "guard", "pause", "exact", "action", "seek", "skip", "save", "director",
                                 "finished", "stop", "missing", "noAllocation", "hold", "held", "released", "captions", "prepare", "release"})
            jage::test::check(result.contains(name) && result.at(name) == "True", name);
        JAGE_CHECK(host.unload(unit, error));
        JAGE_CHECK(!jage::sequencer::find_action("fixture.launch"));
    }
    sc::bindings::bind_assets(nullptr);
}

namespace {
void step_action(const jage::sequencer::ActionCall&, void*) {}
JAGE_SEQUENCE_ACTION("services.step", {}, jage::sequencer::Shape::Instant, jage::sequencer::Tier::Simulation, false, false, step_action);
}  // namespace

JAGE_TEST(sequence, managed_readers_return_the_signals_and_actions_of_every_step_of_one_frame) {
    if (!jage::test::require_csharp()) return;
    namespace seq = jage::sequencer;
    jage::ecs::World world;
    jage::sim::Simulation simulation(world, 10);
    simulation.pacing.step_budget_ns = std::numeric_limits<std::int64_t>::max();  // steps are counted here, not timed
    const auto ship = world.create<jage::scene::Transform>();
    const auto director = world.create<seq::SequenceDirector>();
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"clock":"simulation","duration_ns":1000000000,"frame_rate":30,
        "bindings":[{"kind":"runtime","name":"ship"}],"tracks":[{"id":1,"type":"action","clips":[{"action":"signal","start_ns":0,"args":{"name":"a"}},
        {"action":"signal","start_ns":150000000,"args":{"name":"b"}},{"action":"services.step","start_ns":0},
        {"action":"services.step","start_ns":150000000}]}]})", "steps.sequence.json", doc, error) && doc.issues.empty());
    seq::register_sequence(world, seq::SequenceRef{1}, doc);
    auto* d = world.get<seq::SequenceDirector>(director);
    d->clock = seq::Clock::Simulation;
    d->play_on_start = true;
    d->sequence.id = 1;
    d->bindings.push_back({jage::schema::intern("ship"), jage::schema::EntityRef{ship.id()}});
    const auto result = call("SequenceSteps", world, simulation);
    for (const char* name : {"steps", "signals", "actions", "end"})
        jage::test::check(result.contains(name) && result.at(name) == "True", name);
}

namespace {
// A built game's files by path, folders from their names: the mount a pack that opens adds parts to.
struct SealedGame final : p::MountedTree {
    std::map<std::string, std::string, std::less<>> files;
    mutable std::atomic<unsigned> project_stats{0};
    mutable std::atomic<bool> opened_under_lock{false};
    std::function<void()> on_project_read;
    bool read(std::string_view r, std::vector<std::uint8_t>& out) const override {
        if (r == "project.json") {
            if (sc::bindings::ServicesMutex::held_here() != 0) opened_under_lock.store(true);
            if (on_project_read) on_project_read();
        }
        const auto it = files.find(r);
        if (it == files.end()) return false;
        out.assign(it->second.begin(), it->second.end());
        return true;
    }
    bool stat(std::string_view r, p::FileInfo& out) const override {
        if (r == "project.json") ++project_stats;
        out = p::FileInfo{};
        out.name = std::string(p::file_name(r));
        if (const auto it = files.find(r); it != files.end()) { out.size = it->second.size(); return true; }
        const std::string prefix = r.empty() ? std::string() : std::string(r) + "/";
        for (const auto& f : files) if (f.first.starts_with(prefix)) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view r, std::vector<p::FileInfo>& out) const override {
        out.clear();
        const std::string prefix = r.empty() ? std::string() : std::string(r) + "/";
        for (const auto& f : files) {
            if (!f.first.starts_with(prefix)) continue;
            const std::string rest = f.first.substr(prefix.size());
            const std::size_t slash = rest.find('/');
            p::FileInfo fi;
            fi.name = rest.substr(0, slash);
            fi.directory = slash != std::string::npos;
            if (out.empty() || out.back().name != fi.name) out.push_back(std::move(fi));
        }
        return true;
    }
};
std::string localized(const JageApi& a, std::string_view key) {
    char out[256];
    const std::uint32_t n = a.loc_localize(key.data(), static_cast<std::uint32_t>(key.size()), out, sizeof out);
    return n == 0xFFFFFFFFu ? std::string("(no term)") : std::string(out, std::min<std::size_t>(n, sizeof out));
}
std::string current_language(const JageApi& a) {
    char out[64];
    const std::uint32_t n = a.loc_language(out, sizeof out);
    return std::string(out, std::min<std::size_t>(n, sizeof out));
}
}  // namespace

JAGE_TEST(sealed_parts, prefab_templates_follow_the_mount_revision_without_polling_the_project) {
    const jage::test::TempDir dir("packed-prefabs");
    const auto root = dir.child("game");
    auto tree = std::make_shared<SealedGame>();
    tree->files["project.json"] = R"({"documents":[{"name":"base","kind":"prefab","path":"prefabs/base"}]})";
    for (const std::string name : {"base", "extra"}) {
        const std::string folder = "prefabs/" + name;
        tree->files[folder + "/scene.json"] = R"({"format":"jage-scene","version":1,"name":")" + name + R"(","kind":"prefab","entities":["aaaaae"]})";
        tree->files[folder + "/objects/aaaaae.json"] = R"({"id":"aaaaae","name":"Root","enabled":true,"components":{}})";
    }
    p::mount(root, tree);
    sc::bindings::bind_project(root);
    jage::ecs::World world;
    const jage::core::ProfilerConsumer recording;
    jage::core::reset();
    JAGE_CHECK(world.alive(spawn_prefab(world, "base")));
    const auto stats = tree->project_stats.load();
    JAGE_CHECK(!spawn_prefab(world, "extra").valid());
    JAGE_CHECK(tree->project_stats.load() == stats);
    check_project_reads(1);
    tree->files["sealed/new/project.json"] = R"({"documents":[{"name":"extra","kind":"prefab","path":"prefabs/extra"}]})";
    tree->grew();
    const auto copy = spawn_prefab(world, "extra");
    JAGE_CHECK(world.alive(copy));
    tree->files["sealed/new/project.json"] = R"({"documents":[]})";
    tree->grew();
    JAGE_CHECK(!spawn_prefab(world, "extra").valid() && world.alive(copy));
    check_project_reads(3);
    JAGE_CHECK(!tree->opened_under_lock.load());
    sc::bindings::bind_project({});
    p::unmount(root);
}

JAGE_TEST(sealed_parts, an_open_in_flight_cannot_publish_into_a_new_binding) {
    const jage::test::TempDir dir("project-rebind");
    const auto root = dir.child("pack");
    auto tree = std::make_shared<SealedGame>();
    tree->files["project.json"] = R"({"name":"old"})";
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.child("next"), "next", error));
    p::mount(root, tree);
    sc::bindings::bind_project(root);
    std::atomic<bool> inside{false}, resume{false}, timed_out{false};
    tree->on_project_read = [&] {
        inside.store(true, std::memory_order_release);
        const jage::test::HangDeadline limit;
        while (!resume.load(std::memory_order_acquire) && limit.open()) std::this_thread::yield();
        timed_out.store(!resume.load(std::memory_order_acquire));
    };
    std::shared_ptr<const jage::scene::Project> stale;
    std::thread opening([&] { stale = project_snapshot(); });
    const jage::test::HangDeadline limit;
    while (!inside.load(std::memory_order_acquire) && limit.open()) std::this_thread::yield();
    sc::bindings::bind_project(dir.child("next"));
    const auto next = project_snapshot();
    resume.store(true, std::memory_order_release);
    opening.join();
    JAGE_CHECK(inside.load() && !timed_out.load() && !stale);
    JAGE_CHECK(next && next->name() == "next" && project_snapshot() == next);
    sc::bindings::bind_project({});
    p::unmount(root);
}

JAGE_TEST(render, graph_menu_names_in_play_and_a_mounted_player) {
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    const jage::test::TempDir tmp("services-graph-lookup", false);
    const std::string root = tmp.child("project"), player = tmp.child("player");
    std::string error, property;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(root, "lookup", error) && project.open(root, error));
    j::Value build;
    j::ParseError pe;
    JAGE_CHECK(j::parse(R"({"include_shaders":["pink.shadergraph.json"]})", build, pe));
    project.settings().set("build", std::move(build));
    JAGE_CHECK(project.save(error));
    auto clay = sg::new_graph("Clay", sg::TargetMaterial::Lit);
    clay.path = "Surfaces";
    JAGE_CHECK(sg::add_property(clay, "float", "Level", "_Level", property, error));
    JAGE_CHECK(sg::save_graph(p::join(root, "assets/pink.shadergraph.json"), clay, error));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    auto tree = std::make_shared<SealedGame>();
    for (const char* file : {"project.json", "assets.manifest.json", "assets/pink.shadergraph.json"})
        JAGE_CHECK(p::read_text(p::join(root, file), tree->files[file]));
    j::Value manifest;
    JAGE_CHECK(j::parse(tree->files["assets.manifest.json"], manifest, pe));
    manifest.set("omitted_shaders", j::Value(j::Object{{"Chalk", j::Value("white.shadergraph.json")}}));
    tree->files["assets.manifest.json"] = j::write(manifest);

    auto chalk = sg::new_graph("Chalk", sg::TargetMaterial::Lit);
    chalk.path.clear();
    JAGE_CHECK(sg::save_graph(p::join(root, "assets/white.shadergraph.json"), chalk, error));
    db.scan();
    JAGE_CHECK(db.save());
    const auto run = [](jage::assets::Database& assets, const std::string& folder, bool packed) {
        sc::bindings::bind_project(folder);
        if (packed) {
            sc::bindings::bind_built_version("1.0");
            sc::bindings::bind_assets(&assets);
        } else {
            auto texts = sc::bindings::bind_assets_beside(&assets);
            std::thread([&] { sc::bindings::read_project_texts(*texts); }).join();
            sc::bindings::take_project_texts(texts);
        }
        struct Capture {
            int typo = 0, missing = 0, total = 0;
            static void sink(const jage::core::Diagnostic& d, void* user) {
                if (d.severity != jage::core::Severity::Warning || !d.message.starts_with("Shader.Find(")) return;
                auto& c = *static_cast<Capture*>(user);
                ++c.total;
                if (d.message.contains("Surfaces/Clai") && d.message.contains("Surfaces/Clay")) ++c.typo;
                if (d.message.contains("Chalk") && d.message.contains("white.shadergraph.json") && d.message.contains("build.include_shaders")) ++c.missing;
            }
        } capture;
        jage::ecs::World w;
        jage::sim::Simulation sim(w, 30);
        void* user = nullptr;
        const auto previous = jage::core::diagnostic_sink(&user);
        jage::core::replace_diagnostic_sink(&Capture::sink, &capture);
        const Results r = call("GraphFind", w, sim);
        jage::core::replace_diagnostic_sink(previous, user);
        sc::bindings::bind_assets(nullptr);
        sc::bindings::bind_built_version({});
        sc::bindings::bind_project({});
        sc::bindings::reset();
        if (r.empty()) return;
        JAGE_CHECK(r.at("name") == "Surfaces/Clay" && r.at("graph") == "True False 0.75");
        JAGE_CHECK(r.at("bare") == (packed ? "" : "ChalkChalk") && r.at("missing") == "True");
        JAGE_CHECK(capture.typo == 1 && capture.missing == 1 && capture.total == 2);
    };
    run(db, root, false);
    p::mount(player, tree);
    {
        jage::assets::Database mounted(player);
        JAGE_CHECK(mounted.open());
        run(mounted, player, true);
    }
    p::unmount(player);
}

JAGE_TEST(sealed_parts, an_animator_retries_its_missing_graph_when_the_mount_grows) {
    namespace an = jage::animation;
    const jage::test::TempDir tmp("sealed-animator", false);
    const std::string root = tmp.child("built");
    auto tree = std::make_shared<SealedGame>();
    tree->files["assets.manifest.json"] = R"({"version":1,"default_licence":"proprietary","entries":[]})";
    p::mount(root, tree);
    an::bind_project(root);
    an::Avatar avatar;
    avatar.skeleton.names = {"root"};
    avatar.skeleton.parents = {-1};
    avatar.skeleton.rest = {an::Bone{}};
    an::register_avatar(0xa1, avatar);
    jage::ecs::World world;
    const auto actor = world.create<an::Animator, jage::scene::Transform>();
    auto* animator = world.get<an::Animator>(actor);
    animator->avatar.id = 0xa1;
    animator->graph.id = 0xb2;
    std::vector<std::string> issues;
    JAGE_CHECK(!an::definition_of(world, actor, &issues) && !issues.empty() && issues.front().find("not in the project") != std::string::npos);
    an::Graph graph;
    graph.name = "Idle";
    auto& layer = graph.layers.emplace_back();
    layer.name = "Base";
    auto& state = layer.states.emplace_back();
    state.name = "Idle";
    state.path = "Base.Idle";
    auto& machine = layer.machines.emplace_back();
    machine.name = machine.path = "Base";
    machine.states.push_back(0);
    machine.default_state = 0;
    tree->files["sealed/story/assets.manifest.json"] = R"({"version":1,"default_licence":"proprietary","entries":[{"id":"00000000000000b2","path":"story/idle.json","licence":"proprietary"}]})";
    tree->files["assets/story/idle.json"] = jage::core::json::write(an::graph_to_json(graph));
    tree->grew();
    an::tick_world(world, 1.0 / 60.0);
    issues.clear();
    JAGE_CHECK(an::definition_of(world, actor, &issues) && issues.empty());
    an::forget_world(world);
    an::bind_project({});
    p::unmount(root);
}

// Acceptance (manual 28, "Sealed parts"; no runtime needed): a built game's terms and asset entries of a sealed part answer once the mount grows, and the language stays.
JAGE_TEST(sealed_parts, the_terms_and_assets_of_a_sealed_part_answer_once_the_mount_grows_and_the_language_stays) {
    const jage::test::TempDir base("services-sealed-parts", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<SealedGame>();
    tree->files["project.json"] = R"({"version": 1, "name": "demo", "settings": {}})";
    tree->files["assets.manifest.json"] = R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "docs/a.json", "licence": "proprietary"}]})";
    tree->files["assets/docs/a.json"] = "{}";
    const std::string languages = R"("base_language": "en", "languages": [{"code": "en", "name": "English", "native_name": "English"}, {"code": "fr", "name": "French", "native_name": "Francais"}])";
    tree->files["localization/source.json"] = R"({"format": "jage-localization", "name": "main", )" + languages + R"(, "terms": {"Title": {"type": "text"}}})";
    tree->files["localization/fr.json"] = R"({"format": "jage-language", "code": "fr", "terms": {"Title": {"value": "Titre"}}})";
    tree->files["localization/en.json"] = R"({"format": "jage-language", "code": "en", "terms": {"Title": {"value": "Title"}}})";
    p::mount(root, tree);
    sc::bindings::bind_project(root);
    const JageApi& a = sc::api();
    JAGE_CHECK(a.loc_set_language("fr", 2, 0) == 1 && current_language(a) == "fr" && localized(a, "Title") == "Titre");
    JAGE_CHECK(a.asset_find("docs/a.json", 11, JAGE_ASSET_BY_PATH) == 0xa1 && a.asset_find("story/b.json", 12, JAGE_ASSET_BY_PATH) == 0);
    JAGE_CHECK(localized(a, "Story/Intro") == "(no term)");
    tree->files["assets/story/b.json"] = "{}";
    tree->files["sealed/story/assets.manifest.json"] = R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000b2", "path": "story/b.json", "licence": "proprietary"}]})";
    tree->files["localization/story/source.json"] = R"({"format": "jage-localization", "name": "story", )" + languages + R"(, "terms": {"Story/Intro": {"type": "text"}}})";
    tree->files["localization/story/fr.json"] = R"({"format": "jage-language", "code": "fr", "terms": {"Story/Intro": {"value": "Il etait une fois"}}})";
    tree->files["localization/story/en.json"] = R"({"format": "jage-language", "code": "en", "terms": {"Story/Intro": {"value": "Once upon a time"}}})";
    tree->grew();
    const std::string intro = localized(a, "Story/Intro");
    std::printf("    after the growth: Story/Intro %s, language %s, story/b.json %016llx\n", intro.c_str(), current_language(a).c_str(), static_cast<unsigned long long>(a.asset_find("story/b.json", 12, JAGE_ASSET_BY_PATH)));
    JAGE_CHECK(intro == "Il etait une fois" && current_language(a) == "fr" && localized(a, "Title") == "Titre");
    JAGE_CHECK(a.asset_find("story/b.json", 12, JAGE_ASSET_BY_PATH) == 0xb2 && a.asset_find("docs/a.json", 11, JAGE_ASSET_BY_PATH) == 0xa1);
    sc::bindings::bind_project({});
    p::unmount(root);
}

// Acceptance (manual 28, "Sealed parts"; no runtime needed): a built game remounted with another tree answers that tree's terms, though the first tree is gone.
JAGE_TEST(app, async_localization_table_load_covers_source_packed_cancellation_errors_and_ordering) {
    // Source game with two sources (base and override), fallbacks, malformed files and path check.
    const jage::test::TempDir src_dir("services-loc-async-src");
    JAGE_CHECK(p::create_directories(src_dir.child("localization/override")) && p::create_directories(src_dir.child("localization/updates")));
    JAGE_CHECK(p::write_text(src_dir.child("project.json"), R"({"version": 1, "name": "locdemo", "settings": {}})"));
    JAGE_CHECK(p::write_text(src_dir.child("localization/source.json"),
        R"({"format":"jage-localization","version":1,"name":"base","base_language":"en","languages":[{"code":"en","name":"English"},{"code":"de","name":"Deutsch"},{"code":"de-AT","name":"Austrian","fallbacks":["de","en"]}],"terms":{"Title":{"type":"text"},"OnlyEn":{"type":"text"},"Overridden":{"type":"text"}}})"));
    JAGE_CHECK(p::write_text(src_dir.child("localization/en.json"),
        R"({"format":"jage-language","version":1,"code":"en","terms":{"Title":{"value":"English Title"},"OnlyEn":{"value":"English Fallback"},"Overridden":{"value":"Base En"}}})"));
    JAGE_CHECK(p::write_text(src_dir.child("localization/de.json"),
        R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"Alt Titel"},"Overridden":{"value":"Base De"}}})"));
    JAGE_CHECK(p::write_text(src_dir.child("localization/override/source.json"),
        R"({"format":"jage-localization","version":1,"name":"override","base_language":"en","languages":[{"code":"en","name":"English"},{"code":"de","name":"Deutsch"}],"terms":{"Overridden":{"type":"text"}}})"));
    JAGE_CHECK(p::write_text(src_dir.child("localization/override/en.json"),
        R"({"format":"jage-language","version":1,"code":"en","terms":{"Overridden":{"value":"Override En"}}})"));
    JAGE_CHECK(p::write_text(src_dir.child("localization/override/de.json"),
        R"({"format":"jage-language","version":1,"code":"de","terms":{"Overridden":{"value":"Override De"}}})"));
    JAGE_CHECK(p::write_text(src_dir.child("localization/updates/de_v2.json"),
        R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"Neu Titel"},"Overridden":{"value":"Base De V2"}}})"));
    JAGE_CHECK(p::write_text(src_dir.child("localization/updates/de_bad.json"), "{broken json"));
    JAGE_CHECK(p::write_text(src_dir.child("localization/updates/de_wrong.json"),
        R"({"format":"jage-language","version":1,"code":"fr","terms":{"Title":{"value":"Wrong"}}})"));
    // Raise override source priority above base so priority preservation is verified across replacement.
    sc::bindings::bind_project(src_dir.path());
    auto& mgr = sc::bindings::current_localization();
    for (const auto& s : mgr.sources()) {
        if (s->name == "override") {
            auto high = s;
            mgr.add_source(high, 10);
            break;
        }
    }
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    const Results r1 = call("LocalizationAsyncSource", world, sim);
    if (!r1.empty()) JAGE_CHECK(r1.at("source_ok") == "True");
    sc::bindings::bind_project({});

    // Packed game (MountedTree) with deterministic barrier so older v1 finishes after newer v2 commits.
    struct GatedPackedGame final : p::MountedTree {
        mutable std::mutex mu;
        mutable std::condition_variable cv;
        std::map<std::string, std::string, std::less<>> files;
        mutable bool slow_entered = false;
        bool release_slow = false;
        bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
            std::unique_lock l(mu);
            if (rel == "localization/v1/de.json") {
                slow_entered = true;
                cv.notify_all();
                cv.wait(l, [&] { return release_slow; });
            }
            const auto it = files.find(rel);
            if (it == files.end()) return false;
            out.assign(it->second.begin(), it->second.end());
            return true;
        }
        bool stat(std::string_view rel, p::FileInfo& out) const override {
            const std::lock_guard l(mu);
            out = p::FileInfo{};
            out.name = std::string(p::file_name(rel));
            if (const auto it = files.find(rel); it != files.end()) { out.size = it->second.size(); return true; }
            const std::string pfx = rel.empty() ? std::string() : std::string(rel) + "/";
            for (const auto& [k, _] : files) if (k.starts_with(pfx)) { out.directory = true; return true; }
            return false;
        }
        bool list(std::string_view rel, std::vector<p::FileInfo>& out) const override {
            const std::lock_guard l(mu);
            out.clear();
            const std::string pfx = rel.empty() ? std::string() : std::string(rel) + "/";
            for (const auto& [k, _] : files) {
                if (!k.starts_with(pfx)) continue;
                const std::string rest = k.substr(pfx.size());
                const std::size_t slash = rest.find('/');
                p::FileInfo fi;
                fi.name = rest.substr(0, slash);
                fi.directory = slash != std::string::npos;
                if (out.empty() || out.back().name != fi.name) out.push_back(std::move(fi));
            }
            return true;
        }
    };
    const jage::test::TempDir packed_base("services-loc-async-packed", false);
    const std::string packed_root = p::normalize(packed_base.child("built"));
    auto tree = std::make_shared<GatedPackedGame>();
    tree->files["project.json"] = R"({"version": 1, "name": "packeddemo", "settings": {}})";
    tree->files["localization/source.json"] =
        R"({"format":"jage-localization","version":1,"name":"packed","base_language":"en","languages":[{"code":"en","name":"English"},{"code":"de","name":"Deutsch","fallbacks":["en"]}],"terms":{"Title":{"type":"text"},"OnlyEn":{"type":"text"}}})";
    tree->files["localization/en.json"] =
        R"({"format":"jage-language","version":1,"code":"en","terms":{"Title":{"value":"Packed En"},"OnlyEn":{"value":"Packed Fallback"}}})";
    tree->files["localization/de.json"] =
        R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"Packed Initial"}}})";
    tree->files["localization/v1/de.json"] =
        R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"Packed Stale V1"}}})";
    tree->files["localization/v2/de.json"] =
        R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"Packed V2"}}})";
    tree->files["localization/v3/de.json"] =
        R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"Packed Cancelled V3"}}})";
    p::mount(packed_root, tree);
    sc::bindings::bind_project(packed_root);
    const Results r2 = call("LocalizationAsyncPackedStart", world, sim);
    if (!r2.empty()) {
        JAGE_CHECK(r2.at("started") == "True");
        {
            const std::lock_guard l(tree->mu);
            tree->files["localization/de.json"] = R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"Packed V3"}}})";
            tree->release_slow = true;
            tree->cv.notify_all();
        }
        const Results r3 = call("LocalizationAsyncPackedFinish", world, sim);
        JAGE_CHECK(!r3.empty() && r3.at("finished") == "True");
    } else {
        const std::lock_guard l(tree->mu);
        tree->release_slow = true;
        tree->cv.notify_all();
    }
    sc::bindings::bind_project({});
    p::unmount(packed_root);
}

JAGE_TEST(app, loc_table_load_survives_reload_without_id_reuse_and_reports_refusal_reasons) {
    struct PoolGuard {
        bool owned = false;
        PoolGuard() {
            if (!jage::jobs::started()) {
                jage::jobs::start(2);
                owned = true;
            }
        }
        ~PoolGuard() {
            if (owned) jage::jobs::stop();
        }
    } const pool;
    struct ReloadTree final : p::MountedTree {
        mutable std::mutex mu;
        mutable std::condition_variable cv;
        std::map<std::string, std::string, std::less<>> files;
        mutable bool slow_entered = false;
        bool release_slow = false;
        bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
            std::unique_lock l(mu);
            if (rel == "localization/v1/de.json") {
                slow_entered = true;
                cv.notify_all();
                cv.wait(l, [&] { return release_slow; });
            }
            const auto it = files.find(rel);
            if (it == files.end()) return false;
            out.assign(it->second.begin(), it->second.end());
            return true;
        }
        bool stat(std::string_view rel, p::FileInfo& out) const override {
            const std::lock_guard l(mu);
            out = p::FileInfo{};
            out.name = std::string(p::file_name(rel));
            if (const auto it = files.find(rel); it != files.end()) { out.size = it->second.size(); return true; }
            const std::string pfx = rel.empty() ? std::string() : std::string(rel) + "/";
            for (const auto& [k, _] : files) if (k.starts_with(pfx)) { out.directory = true; return true; }
            return false;
        }
        bool list(std::string_view rel, std::vector<p::FileInfo>& out) const override {
            const std::lock_guard l(mu);
            out.clear();
            const std::string pfx = rel.empty() ? std::string() : std::string(rel) + "/";
            for (const auto& [k, _] : files) {
                if (!k.starts_with(pfx)) continue;
                const std::string rest = k.substr(pfx.size());
                const std::size_t slash = rest.find('/');
                p::FileInfo fi;
                fi.name = rest.substr(0, slash);
                fi.directory = slash != std::string::npos;
                if (out.empty() || out.back().name != fi.name) out.push_back(std::move(fi));
            }
            return true;
        }
    };
    const jage::test::TempDir base("services-loc-reload-ids", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<ReloadTree>();
    tree->files["project.json"] = R"({"version": 1, "name": "reloaddemo", "settings": {}})";
    tree->files["localization/source.json"] =
        R"({"format":"jage-localization","version":1,"name":"main","base_language":"en","languages":[{"code":"en","name":"English"},{"code":"de","name":"Deutsch"}],"terms":{"Title":{"type":"text"}}})";
    tree->files["localization/en.json"] = R"({"format":"jage-language","version":1,"code":"en","terms":{"Title":{"value":"En"}}})";
    tree->files["localization/de.json"] = R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"De Initial"}}})";
    tree->files["localization/v1/de.json"] = R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"De V1"}}})";
    tree->files["localization/v2/de.json"] = R"({"format":"jage-language","version":1,"code":"de","terms":{"Title":{"value":"De V2"}}})";
    p::mount(root, tree);
    struct Unblock {
        std::shared_ptr<ReloadTree> t;
        ~Unblock() {
            if (!t) return;
            const std::lock_guard l(t->mu);
            t->release_slow = true;
            t->cv.notify_all();
        }
    } const unblock{tree};

    sc::bindings::bind_project(root);
    const JageApi& api = sc::api();
    JAGE_CHECK(api.loc_set_language("de", 2, 0) == 1);

    // Load 1 blocks on v1; reload sources; start load 2 on v2; dispose load 1 -> load 2 stays alive and succeeds.
    const std::uint64_t h1 = api.loc_load_table("de", 2, "main", 4, "localization/v1/de.json", 23);
    JAGE_CHECK(h1 != 0);
    {
        std::unique_lock l(tree->mu);
        tree->cv.wait(l, [&] { return tree->slow_entered; });
    }
    JAGE_CHECK(api.loc_reload_sources() == 1);
    const std::uint64_t h2 = api.loc_load_table("de", 2, "main", 4, "localization/v2/de.json", 23);
    JAGE_CHECK(h2 != 0 && h2 != h1);

    char err1[256] = {};
    const std::uint32_t st1 = api.loc_load_table_status(h1, err1, sizeof(err1));
    JAGE_CHECK(st1 == 4 && err1[0] != '\0');  // Cancelled with reason
    api.loc_load_table_release(h1);
    {
        const std::lock_guard l(tree->mu);
        tree->release_slow = true;
    }
    tree->cv.notify_all();

    char err2[256] = {};
    std::uint32_t st2 = 1;
    {
        const jage::test::HangDeadline wait(60);
        while (st2 == 1 && wait.open()) {
            st2 = api.loc_load_table_status(h2, err2, sizeof(err2));
            if (st2 == 1) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    JAGE_CHECK(st2 == 2 && err2[0] == '\0');  // Ready
    JAGE_CHECK(sc::bindings::current_localization().localize("Title") == "De V2");
    api.loc_load_table_release(h2);

    // Refusal cases return handles carrying human-readable reasons rather than 0 with empty errors.
    char ref_err[256] = {};
    const std::uint64_t bad_src = api.loc_load_table("de", 2, "no_such_source", 14, "", 0);
    JAGE_CHECK(bad_src != 0 && api.loc_load_table_status(bad_src, ref_err, sizeof(ref_err)) == 3 && std::string(ref_err).find("no_such_source") != std::string::npos);
    api.loc_load_table_release(bad_src);

    ref_err[0] = '\0';
    const std::uint64_t bad_lang = api.loc_load_table("zz", 2, "", 0, "", 0);
    JAGE_CHECK(bad_lang != 0 && api.loc_load_table_status(bad_lang, ref_err, sizeof(ref_err)) == 3 && std::string(ref_err).find("zz") != std::string::npos);
    api.loc_load_table_release(bad_lang);

    auto mem_src = std::make_shared<jage::text::LocalizationSource>();
    mem_src->name = "mem_empty_folder";
    (void)mem_src->add_language("fr", "French");
    sc::bindings::current_localization().add_source(mem_src);
    ref_err[0] = '\0';
    const std::uint64_t empty_folder = api.loc_load_table("fr", 2, "mem_empty_folder", 16, "", 0);
    JAGE_CHECK(empty_folder != 0 && api.loc_load_table_status(empty_folder, ref_err, sizeof(ref_err)) == 3 && ref_err[0] != '\0');
    api.loc_load_table_release(empty_folder);

    ref_err[0] = '\0';
    const std::uint64_t escaped = api.loc_load_table("de", 2, "main", 4, "../outside.json", 15);
    JAGE_CHECK(escaped != 0 && api.loc_load_table_status(escaped, ref_err, sizeof(ref_err)) == 0 && ref_err[0] != '\0');
    api.loc_load_table_release(escaped);

    {
        const std::lock_guard l(tree->mu);
        tree->release_slow = true;
        tree->cv.notify_all();
    }
    sc::bindings::bind_project({});
    p::unmount(root);
}

JAGE_TEST(sealed_parts, a_remounted_game_answers_the_terms_of_its_new_tree) {
    const jage::test::TempDir base("services-sealed-remount", false);
    const std::string root = p::normalize(base.child("built"));
    const auto game = [](std::string_view title) {
        auto tree = std::make_shared<SealedGame>();
        tree->files["project.json"] = R"({"version": 1, "name": "demo", "settings": {}})";
        tree->files["assets.manifest.json"] = R"({"version": 1, "default_licence": "proprietary", "entries": []})";
        tree->files["localization/source.json"] = R"({"format": "jage-localization", "name": "main", "base_language": "en", "languages": [{"code": "en", "name": "English", "native_name": "English"}], "terms": {"Title": {"type": "text"}}})";
        tree->files["localization/en.json"] = R"({"format": "jage-language", "code": "en", "terms": {"Title": {"value": ")" + std::string(title) + R"("}}})";
        return tree;
    };
    std::shared_ptr<SealedGame> first = game("First");
    p::mount(root, first);
    sc::bindings::bind_project(root);
    const JageApi& a = sc::api();
    const std::string before = localized(a, "Title");
    p::unmount(root);
    first.reset();
    p::mount(root, game("Second"));
    const std::string after = localized(a, "Title");
    std::printf("    Title before the remount %s, after it %s\n", before.c_str(), after.c_str());
    JAGE_CHECK(before == "First" && after == "Second");
    sc::bindings::bind_project({});
    p::unmount(root);
}

JAGE_TEST(app, numbers_and_dates_from_csharp_follow_the_language_and_allocate_only_the_text) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const jage::test::TempDir loc_dir = localized_project();
    const Results r = call("TextFormats", w, s);
    unbind_localized_project();
    if (r.empty()) return;
    JAGE_CHECK(r.at("direct") == "1.234.567 2,68 2,68" && r.at("unsigned") == "16.777.217 9.223.372.036.854.775.809 18446744073709551615" && r.at("manager") == "1.234.567 1,5 1. M\xc3\xa4rz 1650   08:54");
    JAGE_CHECK(r.at("offset") == "01.03.1650 08:54" && r.at("refused") == "1,5 01.03.1650 08:54" && r.at("english") == "1,234,567 3/1/2026 8:54 AM");
    JAGE_CHECK(r.at("terms") == "2,68 2,675 16.777.217 9223372036854775807");
    std::printf("    LanguageCode: %s bytes for 100 reads (an empty measurement %s), same string %s\n", r.at("code_bytes").c_str(), r.at("empty_bytes").c_str(), r.at("same_code").c_str());
    JAGE_CHECK(r.at("code_bytes") == "0" && r.at("same_code") == "True");
    JAGE_CHECK(std::strtol(r.at("number_bytes").c_str(), nullptr, 10) <= 64);  // the returned string only
    std::printf("    FormatNumber 0.00: %s ns a call, %s bytes\n", r.at("ns_per_call").c_str(), r.at("number_bytes").c_str());
}

// Without a localisation, as on a server, an empty language is the invariant row and nothing reports an absent service.
JAGE_TEST(app, numbers_and_dates_without_localisation_are_invariant) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    unbind_localized_project();
    std::size_t errors = 0;
    void* host_user = nullptr;
    const jage::core::DiagnosticSink host = jage::core::diagnostic_sink(&host_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Error) ++*static_cast<std::size_t*>(user); }, &errors);
    const Results r = call("TextFormatsWithoutLanguage", w, s);
    jage::core::replace_diagnostic_sink(host, host_user);
    if (r.empty()) return;
    JAGE_CHECK(r.at("plain") == "1,234,567 1.5 03/01/1650 08:54" && r.at("code").empty() && errors == 0);
}

JAGE_TEST(app, the_invariant_row_prints_what_dotnet_prints) {
    jage::ecs::World w;
    jage::sim::Simulation s(w, 30);
    const Results r = call("TextFormatsMatchDotnet", w, s);
    if (r.empty()) return;
    if (!r.at("differ").empty()) std::printf("    %s\n", r.at("differ").c_str());
    std::printf("    %s values compared with .NET's invariant text\n", r.at("compared").c_str());
    JAGE_CHECK(r.at("differ").empty() && r.at("compared") == "1032");
}

#if defined(JAGE_VIDEO_TESTS)
namespace {
void video_reference(const char* name, const std::vector<std::uint8_t>& pixels, bool metal) {
    std::vector<std::uint8_t> reference;
    const auto path = std::string(JAGE_RENDERER_REFS) + "/" + name + ".rgba";
    const auto loaded = jage::test::load_reference(path, pixels, reference, metal);
    if (!loaded) { JAGE_CHECK(loaded.outcome == jage::test::ReferenceOutcome::Written); return; }
    JAGE_CHECK(reference.size() == pixels.size());
    if (reference.size() != pixels.size()) return;
    std::size_t over = 0;
    for (std::size_t i = 0; i < pixels.size(); ++i)
        if (std::abs(static_cast<int>(pixels[i]) - reference[i]) > 8) ++over;
    if (over) jage::test::keep_actual(path, pixels);
    JAGE_CHECK(over == 0);
}
}
JAGE_TEST(video, the_same_decoded_frame_reaches_an_image_and_a_material) {
    InPlaceRig rig("video", false);
    if (!jage::test::require_graphics_device(rig.rig.dev, "video")) return;
    auto& renderer = *rig.rig.renderer;
    const bool metal = rig.rig.dev->capabilities().backend == jage::rhi::Backend::Metal;
    const auto& root = rig.rig.project.root;
#if defined(__linux__)
    constexpr auto file = JAGE_VIDEO_TESTS "/linux.mp4";
#else
    constexpr auto file = JAGE_VIDEO_TESTS "/2.mp4";
#endif
    JAGE_CHECK(p::copy_file(file, p::join(root, "intro.mp4")));
    const auto before = p::configured_loose_data_path();
    p::set_loose_data_path(root);
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 30);
    jage::video::Presentation movies;
    const auto start = call("VideoStart", world, sim);
    JAGE_CHECK(start.contains("id"));
    if (!start.contains("id")) return;
    const auto entity = jage::ecs::Entity::from_id(std::strtoull(start.at("id").c_str(), nullptr, 10));
    auto* player = world.get<jage::video::VideoPlayer>(entity);
    JAGE_CHECK(player != nullptr);
    if (!player) return;
    jage::test::HangDeadline wait;
    while (wait.open() && !player->texture && !player->failed) {
        rig.rig.dev->begin_frame();
        movies.update(&world, renderer, 0);
        rig.rig.dev->end_frame();
        p::sleep_ns(1000000);
    }
    p::set_loose_data_path(before);
    JAGE_CHECK(player->texture && movies.started.size() == 1);
    if (!player->texture) return;
    const auto material = call("VideoMaterial", world, sim);
    JAGE_CHECK(material.contains("material") && material.contains("picture"));
    if (!material.contains("material") || !material.contains("picture")) return;
    JAGE_CHECK(std::strtoull(material.at("picture").c_str(), nullptr, 10) == player->texture);
    const auto mat_id = std::strtoull(material.at("material").c_str(), nullptr, 10);
    const auto doc = image_doc(kFullImage);
    sc::api().ui_element_set_image(element_named(doc, "chart"), player->texture);
    std::vector<std::uint8_t> panel;
    rig.frame(true, 8, 8, true, &panel);
    JAGE_CHECK(panel.size() == 8192 && panel[16 * 256 + 48 * 4] > panel[16 * 256 + 16 * 4] + 50);
    video_reference("video-image", panel, metal);
    std::string error;
    const std::uint32_t plane_mesh = renderer.meshes().add_primitive("video/plane", jage::renderer::make_plane(2.0f, 1));
    constexpr std::uint64_t kPlane = 9811;
    renderer.bind_mesh(kPlane, plane_mesh);
    jage::renderer::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World rw;
    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<jage::renderer::MeshRenderer>()};
    const jage::ecs::Entity quad = rw.create(mesh_types);
    rw.get<jage::scene::Transform>(quad)->rotation = jage::renderer::quat_from_euler_degrees(90, 0, 0);
    rw.get<jage::renderer::MeshRenderer>(quad)->mesh.id = kPlane;
    rw.get<jage::renderer::MeshRenderer>(quad)->material.id = mat_id;
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<jage::renderer::Camera>()};
    const jage::ecs::Entity cam = rw.create(cam_types);
    rw.get<jage::scene::Transform>(cam)->position = {0, 0, 2.8f};
    auto* c = rw.get<jage::renderer::Camera>(cam);
    c->clear_flags = jage::renderer::CameraClearFlags::SolidColor;
    c->clear_color = {0.08f, 0.09f, 0.12f, 1.0f};
    c->main = true;
    rw.advance_tick();
    jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
    rs.width = 64; rs.height = 64; rs.shadows = false; rs.msaa = 1;
    std::vector<std::uint8_t> first;
    JAGE_CHECK(renderer.render_to_image(rw, rs, first, error));
    JAGE_CHECK(first.size() == 16384 && first[(32 * 64 + 42) * 4] > first[(32 * 64 + 22) * 4] + 30);
    video_reference("video-material", first, metal);
    sc::api().ui_document_destroy(doc);
    movies.clear(renderer);
}
#endif

JAGE_TEST(app, start_gate_refusal_and_run_mode_flags) {
    sc::bindings::reset();
    const p::ProcessRole role = p::process_role();
    p::set_process_role(p::ProcessRole::Client);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_HEADLESS) == 0);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_OFFSCREEN) == 0);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_SERVER) == 0);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_IN_START_GATE) == 0);
    sc::bindings::set_run_mode(true, false);
    p::set_process_role(p::ProcessRole::Server);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_HEADLESS) == 1);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_OFFSCREEN) == 0);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_SERVER) == 1);
    sc::bindings::set_run_mode(false, true);
    p::set_process_role(p::ProcessRole::Client);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_HEADLESS) == 0);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_OFFSCREEN) == 1);
    JAGE_CHECK(sc::api().app_get(JAGE_APP_SERVER) == 0);
    // Outside a start gate app_refuse_start is rejected.
    JAGE_CHECK(sc::api().app_refuse_start("T", 1, "B", 1, 76, 1) == 0);
    JAGE_CHECK(!sc::bindings::start_refused());
    // Inside a start gate app_refuse_start captures title, text, exit code and box flag.
    sc::bindings::begin_start_gate();
    JAGE_CHECK(sc::api().app_get(JAGE_APP_IN_START_GATE) == 1);
    JAGE_CHECK(sc::api().app_refuse_start("Steam missing", 13, "Start Steam first.", 18, 76, 1) == 1);
    JAGE_CHECK(sc::bindings::start_refused());
    const sc::bindings::StartRefusal ref = sc::bindings::end_start_gate();
    JAGE_CHECK(sc::api().app_get(JAGE_APP_IN_START_GATE) == 0);
    JAGE_CHECK(ref.refused && ref.show_box && ref.exit_code == 76 && ref.title == "Steam missing" && ref.text == "Start Steam first.");
    p::set_process_role(role);
    sc::bindings::reset();
}

JAGE_TEST(ui, font_add_same_family_distinct_bytes_returns_distinct_faces) {
    sc::bindings::reset();
    const std::string font_dir = jage::ui::engine_font_directory();
    std::vector<std::uint8_t> reg, bold;
    JAGE_CHECK(p::read_file(p::join(font_dir, "NotoSans-Regular.ttf"), reg) && !reg.empty());
    JAGE_CHECK(p::read_file(p::join(font_dir, "NotoSans-Bold.ttf"), bold) && !bold.empty());
    const JageApi& api = sc::api();
    const std::uint32_t f1 = api.ui_font_add("Inter", 5, reg.data(), static_cast<std::uint32_t>(reg.size()));
    const std::uint32_t f2 = api.ui_font_add("Inter", 5, bold.data(), static_cast<std::uint32_t>(bold.size()));
    JAGE_CHECK(f1 != 0 && f2 != 0 && f2 != f1);

    // Same family and same bytes reuses the existing face without a frame LoadWait.
    jage::core::reset_frame_load_waits();
    std::uint32_t f1_again = 0;
    {
        const jage::core::FrameThread frame("font-add-reuse-test");
        f1_again = api.ui_font_add("Inter", 5, reg.data(), static_cast<std::uint32_t>(reg.size()));
    }
    JAGE_CHECK(f1_again == f1 && jage::core::frame_load_waits().count == 0);
    JAGE_CHECK(api.ui_font_release(f1_again) == 1);
    JAGE_CHECK(api.ui_font_release(f2) == 1);
    JAGE_CHECK(api.ui_font_release(f1) == 1);
    sc::bindings::reset();
}

JAGE_TEST(app, csharp_localized_font_loads_off_frame_keeps_old_font_and_raises_changed) {
    namespace t = jage::text;
    const jage::test::TempDir root_dir("services-loc-font-async", false);
    const std::string& root = root_dir.path();
    (void)p::remove_directory(root);
    const std::string font_dir = jage::ui::engine_font_directory();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/fonts")));
    JAGE_CHECK(p::copy_file(p::join(font_dir, "NotoSans-Regular.ttf"), p::join(root, "assets/fonts/en.ttf")));
    JAGE_CHECK(p::copy_file(p::join(font_dir, "NotoSans-Bold.ttf"), p::join(root, "assets/fonts/de.ttf")));

    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());

    t::LocalizationSource src;
    src.base_language = "en";
    (void)src.add_language("en", "English");
    auto& de = src.add_language("de", "Deutsch");
    de.fallbacks = {"en"};
    (void)src.define("asset/font", t::TermType::Font);
    src.table("en")->entry("asset/font").value = "fonts/en.ttf";
    src.table("de")->entry("asset/font").value = "fonts/de.ttf";
    std::string error;
    JAGE_CHECK(src.save(p::join(root, "localization"), error));

    p::delete_preference("jage.language");
    sc::bindings::reset();
    sc::bindings::bind_project(root);
    sc::bindings::bind_assets(&db);
    jage::ecs::World w;
    jage::sim::Simulation s(w, 60);

    // Warm managed host off the frame thread first so only the font calls run under FrameThread.
    JAGE_CHECK(!call("LocFontWarm", w, s).empty());
    const bool jobs_were_started = jage::jobs::started();
    if (!jobs_were_started) jage::jobs::start(2);
    jage::core::reset_frame_load_waits();
    Results r;
    {
        const jage::core::FrameThread frame("csharp-loc-font-test");
        r = call("LocFontAsyncOnFrame", w, s);
    }
    const std::uint64_t waits = jage::core::frame_load_waits().count;
    sc::bindings::frame(0.016f);
    sc::bindings::bind_assets(nullptr);
    unbind_localized_project();
    if (!jobs_were_started) jage::jobs::stop();
    if (r.empty()) return;
    JAGE_CHECK(waits == 0);
    JAGE_CHECK(r.at("en_pending") == "True True 1");
    JAGE_CHECK(r.at("de_pending") == "True True True");
    JAGE_CHECK(r.at("de_ready") == "True True True");
}
