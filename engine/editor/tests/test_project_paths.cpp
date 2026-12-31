// Paths a command takes relative to the project (manual 14, "Paths a command takes"): one checked resolver, refusals named, nothing written outside.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

j::Value parse(const std::string& text) { j::Value v; j::ParseError e; (void)j::parse(text, v, e); return v; }
std::string quoted(const std::string& s) { return j::write(j::Value(s)); }

constexpr const char* kSentinel = R"({"format": "jage-audio-mixer", "version": 1, "buses": [{"id": "outside", "volume": 0.5}]})";

// A project and a folder beside it whose files no command may change.
struct Fixture {
    jage::test::TempDir project_dir, outside_dir;
    std::string root, outside;
    ed::Session s;
    explicit Fixture(const char* tag) : project_dir(tag, false), outside_dir(std::string(tag) + "-outside"), root(project_dir.path()), outside(outside_dir.path()) {
        std::string error;
        if (!jage::scene::Project::create(root, "demo", error)) std::printf("    %s\n", error.c_str());
        s.autosave_enabled = false;
        if (!s.open_project(root, error)) std::printf("    %s\n", error.c_str());
        if (!p::write_text(p::join(outside, "main.mixer.json"), kSentinel)) std::printf("    cannot write the sentinel\n");
    }
    ed::CommandResult run(const char* name, const std::string& json) { return s.run(name, parse(json)); }
    // the outside folder holds the sentinel, byte for byte, and nothing else
    [[nodiscard]] bool outside_untouched() const {
        std::vector<p::FileInfo> entries;
        std::string text;
        return p::list_directory(outside, entries) && entries.size() == 1 && entries[0].name == "main.mixer.json" &&
               p::read_text(p::join(outside, "main.mixer.json"), text) && text == kSentinel;
    }
};

bool refused(const ed::CommandResult& r, const char* needle) {
    if (r.ok) { std::printf("    accepted where a refusal was expected\n"); return false; }
    if (r.error.find(needle) == std::string::npos) { std::printf("    error without \"%s\": %s\n", needle, r.error.c_str()); return false; }
    return true;
}

}  // namespace

// audio.bus.define joined its path to the project folder, so a '..' wrote beside the project.
JAGE_TEST(project_paths, a_dot_dot_that_climbs_out_is_refused_by_every_class_and_nothing_outside_changes) {
    Fixture f("paths-dotdot");
    const std::string up = "../" + std::string(p::file_name(f.outside)) + "/main.mixer.json";
    JAGE_CHECK(refused(f.run("audio.bus.define", R"({"bus": "a", "path": )" + quoted(up) + "}"), "climbs out"));
    JAGE_CHECK(refused(f.run("audio.bus.remove", R"({"bus": "outside", "path": )" + quoted(up) + "}"), "climbs out"));
    JAGE_CHECK(refused(f.run("audio.mixer.save", R"({"path": )" + quoted(up) + "}"), "climbs out"));
    JAGE_CHECK(refused(f.run("anim.graph.new", R"({"path": "../../)" + std::string(p::file_name(f.outside)) + R"(/g.animgraph.json"})"), "below the assets folder"));
    // an output a command writes: a relative path that climbs out is refused, an absolute one is the typed caller's own choice
    std::string file, error;
    const std::vector<std::uint8_t> bytes{1, 2, 3};
    JAGE_CHECK(!ed::write_project_output(f.s, "../" + std::string(p::file_name(f.outside)) + "/shot.png", bytes, file, error) && error.find("climbs out") != std::string::npos);
    JAGE_CHECK(!ed::project_file(f.s, "a/../../x.png", file, error) && error.find("climbs out") != std::string::npos);
    JAGE_CHECK(f.outside_untouched());
    const jage::test::TempDir elsewhere("paths-dotdot-abs");
    JAGE_CHECK(ed::write_project_output(f.s, p::join(elsewhere.path(), "shot.png"), bytes, file, error) && p::exists(p::join(elsewhere.path(), "shot.png")));
    // a '..' that folds back inside stays a path below the project
    JAGE_CHECK(f.run("audio.bus.define", R"({"bus": "a", "path": "assets/x/../audio/main.mixer.json"})").ok && p::exists(p::join(f.root, "assets/audio/main.mixer.json")));
}

// An absolute path named any file: the project-relative commands joined it below the project or opened it as given.
JAGE_TEST(project_paths, an_absolute_path_is_refused_where_a_command_takes_a_project_path) {
    Fixture f("paths-absolute");
    const std::string target = p::join(f.outside, "main.mixer.json");
    JAGE_CHECK(refused(f.run("audio.bus.define", R"({"bus": "a", "path": )" + quoted(target) + "}"), "is absolute"));
    JAGE_CHECK(refused(f.run("audio.bus.remove", R"({"bus": "outside", "path": )" + quoted(target) + "}"), "is absolute"));
    JAGE_CHECK(refused(f.run("audio.mixer.save", R"({"path": )" + quoted(target) + "}"), "is absolute"));
    JAGE_CHECK(refused(f.run("anim.graph.new", R"({"path": )" + quoted(p::join(f.outside, "g.animgraph.json")) + "}"), "below the assets folder"));
    JAGE_CHECK(refused(f.run("audio.play", R"({"clip": )" + quoted(target) + "}"), "is absolute"));
    JAGE_CHECK(f.outside_untouched());
}

// A folder link inside the project that points out was followed; on Windows the link is a junction.
JAGE_TEST(project_paths, a_folder_link_or_junction_that_leads_out_is_refused_and_nothing_outside_changes) {
    Fixture f("paths-folder-link");
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets")));
    if (!p::create_directory_link(f.outside, p::join(f.root, "assets/audio"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    JAGE_CHECK(refused(f.run("audio.bus.define", R"({"bus": "a"})"), "outside"));
    JAGE_CHECK(refused(f.run("audio.bus.remove", R"({"bus": "outside"})"), "outside"));
    JAGE_CHECK(refused(f.run("audio.mixer.save", "{}"), "outside"));
    JAGE_CHECK(refused(f.run("anim.graph.new", R"({"path": "audio/g.animgraph.json"})"), "below the assets folder"));
    std::string file, error;
    JAGE_CHECK(!ed::write_project_output(f.s, "assets/audio/shot.png", std::vector<std::uint8_t>{1}, file, error) && error.find("outside") != std::string::npos);
    JAGE_CHECK(f.outside_untouched());
}

// A file link at the named file was written through; Windows makes one only with a privilege.
JAGE_TEST(project_paths, a_file_link_that_leads_out_is_refused_and_the_file_it_names_stays_unchanged) {
    Fixture f("paths-file-link");
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/audio")));
    if (!p::create_symlink(p::join(f.outside, "main.mixer.json"), p::join(f.root, "assets/audio/main.mixer.json"))) {
        std::printf("    skipped: this system makes no file link without a privilege\n");
        return;
    }
    JAGE_CHECK(refused(f.run("audio.bus.define", R"({"bus": "a"})"), "outside"));
    JAGE_CHECK(refused(f.run("audio.bus.remove", R"({"bus": "outside"})"), "outside"));
    JAGE_CHECK(refused(f.run("audio.mixer.save", "{}"), "outside"));
    JAGE_CHECK(f.outside_untouched());
}
