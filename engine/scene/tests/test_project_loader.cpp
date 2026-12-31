// The one loader of a project's settings (manual 11, "Project settings in every host").
#include <optional>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scene;
namespace j = jage::core::json;

namespace {
// a loader of client hosts only, and what it last took
std::string g_took;
constexpr std::string_view kTestKeys[] = {"loader_test"};
void take(const sc::ProjectLoad& p, std::vector<std::string>& issues) {
    const j::Value* v = p.find("loader_test.deep.value");
    g_took = p.project == nullptr ? "none" : v != nullptr && v->is_number() ? std::to_string(v->as_int()) : "unset";
    if (v != nullptr && !v->is_number()) issues.emplace_back("loader_test.deep.value is a number");
}
JAGE_PROJECT_LOADER("loader-test", kTestKeys, sc::kClientHosts, "a test's row", &take, nullptr);

void write_settings(const std::string& folder, const char* settings, const char* profile) {
    std::string text;
    j::Value doc, own, of_profile;
    j::ParseError e;
    const std::string file = jage::platform::join(folder, "project.json");
    JAGE_CHECK(jage::platform::read_text(file, text) && j::parse(text, doc, e) && j::parse(settings, own, e) && j::parse(profile, of_profile, e));
    doc.set("settings", own);
    doc.set("profiles", j::Value(j::Array{j::Value(j::Object{{"name", j::Value("handheld")}, {"settings", of_profile}})}));
    JAGE_CHECK(jage::platform::write_text(file, j::write(doc)));
}
}  // namespace

JAGE_TEST(project_loader, a_profile_lies_over_the_project_and_an_unload_gives_the_engines_values_back) {
    const jage::test::TempDir dir("project-loader", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "Loader", error));
    write_settings(dir.path(), R"({"time": {"base_rate_hz": 50, "maximum_particle_step_s": 0.02}, "loader_test": {"deep": {"value": 1, "other": 2}}})", R"({"time": {"base_rate_hz": 25}, "loader_test": {"deep": {"value": 7}}})");
    sc::Project project;
    JAGE_CHECK(project.open(dir.path(), error));
    JAGE_CHECK(sc::load_project(sc::ProjectHost::Play, project).empty() && jage::sim::project_base_hz() == 50 && g_took == "1" && sc::loaded_project_host() == sc::ProjectHost::Play);
    JAGE_CHECK(sc::load_project(sc::ProjectHost::Built, project, "handheld").empty() && jage::sim::project_base_hz() == 25 && g_took == "7");
    sc::unload_project();
    JAGE_CHECK(!sc::loaded_project_host() && jage::sim::project_base_hz() == jage::sim::kDefaultBaseHz && jage::sim::project_base_hz(0) == 0 && g_took == "none");
    // a row that leaves a host out is not run there
    g_took = "untouched";
    JAGE_CHECK(sc::load_project(sc::ProjectHost::Server, project).empty() && jage::sim::project_base_hz() == 50 && g_took == "untouched");
    sc::unload_project();
}

JAGE_TEST(project_loader, a_value_a_loader_refuses_is_named_and_leaves_the_engines_own) {
    const jage::test::TempDir dir("project-loader-bad", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "Loader", error));
    write_settings(dir.path(), R"({"time": {"base_rate_hz": "fast"}, "loader_test": {"deep": {"value": "x"}}})", "{}");
    sc::Project project;
    JAGE_CHECK(project.open(dir.path(), error));
    const std::vector<std::string> issues = sc::load_project(sc::ProjectHost::Editor, project);
    JAGE_CHECK(issues.size() == 2 && jage::sim::project_base_hz() == jage::sim::kDefaultBaseHz);
    for (const std::string& i : issues) JAGE_CHECK(i.starts_with("time.base_rate_hz") || i.starts_with("loader_test.deep.value"));
    sc::unload_project();
}

// A load of a scene the build left out names the build as the reason; the census's run knows the list, a built game says what it can be.
JAGE_TEST(project_loader, a_scene_the_build_leaves_out_is_named_as_left_out) {
    const jage::test::TempDir dir("project-left-out", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "LeftOut", error));
    sc::Project project;
    JAGE_CHECK(project.open(dir.path(), error) && project.add_document("greybox", "scene", false, false, &error) && project.save(error));
    const sc::LeftOutFiles left_out{{"assets/dev/grey.png", "assets/dev2/", "scenes/greybox/"}};
    JAGE_CHECK(left_out.has("scenes/greybox/objects/a.json") && left_out.has("scenes/greybox/") && left_out.has("assets/dev/grey.png") && left_out.has("assets/dev2/x/y.png"));
    JAGE_CHECK(!left_out.has("scenes/greybox2/scene.json") && !left_out.has("scenes/greybox") && !left_out.has("assets/dev/grey.png.meta") && !left_out.has("assets/dev/") && !left_out.has(""));
    const auto text = [&](const char* name, std::optional<sc::ProjectHost> host) { return sc::missing_scene_text(dir.path(), name, host); };
    JAGE_CHECK(text("greybox", sc::ProjectHost::Play) == "no scene document greybox in the project");
    JAGE_CHECK(text("greybox", sc::ProjectHost::Built).find("ship_development") != std::string::npos);
    sc::set_left_out_files(left_out);
    JAGE_CHECK(text("greybox", sc::ProjectHost::Play).starts_with("the build leaves the scene greybox out as development-only"));
    JAGE_CHECK(text("lake", sc::ProjectHost::Play) == "no scene document lake in the project");
    sc::left_out_files().take_from(project);
    JAGE_CHECK(!project.loadable("greybox") && project.loadable("main"));
    sc::set_left_out_files({});
}

// Bug: a scene name may hold "/", and a shipped dev/arena went with the development scene dev by the folder they share.
JAGE_TEST(project_loader, a_scene_below_a_left_out_one_stays) {
    const jage::test::TempDir dir("project-left-out-below", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "Below", error));
    sc::Project project;
    JAGE_CHECK(project.open(dir.path(), error));
    for (const char* name : {"dev", "dev/arena", "dev/arena/sketch", "main/greybox"}) JAGE_CHECK(project.add_document(name, "scene", false, false, &error));
    JAGE_CHECK(project.save(error));
    const sc::LeftOutFiles left_out = sc::LeftOutFiles::of({"scenes/main/greybox/", "scenes/dev/", "scenes/dev/arena/sketch/"}, project);
    JAGE_CHECK(left_out.kept == std::vector<std::string>{"scenes/dev/arena/"});
    JAGE_CHECK(left_out.has("scenes/dev/scene.json") && left_out.has("scenes/dev/objects/") && left_out.has("scenes/dev/arena/sketch/scene.json") && left_out.has("scenes/main/greybox/"));
    JAGE_CHECK(!left_out.has("scenes/dev/arena/scene.json") && !left_out.has("scenes/dev/arena/objects/a.json") && !left_out.has("scenes/main/scene.json"));
    // a folder with a kept one below it is walked
    JAGE_CHECK(!left_out.has("scenes/dev/") && !left_out.has("scenes/dev/arena/") && left_out.lists("scenes/dev/"));
    sc::set_left_out_files(left_out);
    JAGE_CHECK(sc::missing_scene_text(dir.path(), "dev", sc::ProjectHost::Play).starts_with("the build leaves the scene dev out as development-only"));
    left_out.take_from(project);
    JAGE_CHECK(project.documents().size() == 2 && project.loadable("main") && project.loadable("dev/arena"));
    sc::set_left_out_files({});
}
