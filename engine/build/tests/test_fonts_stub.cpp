// Stub-linked build executable (no JAGE_FONT_SUBSETTER): Latin-only client build succeeds and ships the whole SC face.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/font_subset.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/text_layout.hpp"

namespace b = jage::build;
namespace p = jage::platform;

JAGE_TEST(fonts_stub, a_stub_linked_client_build_of_a_latin_project_succeeds_and_ships_whole_sc) {
    JAGE_CHECK(!jage::assets::font_subsetter_available());
    const jage::test::TempDir tmp("build-fonts-stub", false);
    const std::string& dir = tmp.path();
    const std::string project = p::join(dir, "project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "StubFontTest", error));
    const std::string runtime = p::join(dir, "runtime");
    JAGE_CHECK(p::create_directories(p::join(runtime, "csharp")) && p::create_directories(p::join(runtime, "fonts")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_file(p::join(runtime, "jage-player"), std::vector<std::uint8_t>(1024, 0x5a)));
    JAGE_CHECK(p::write_text(p::join(runtime, "csharp/Jage.Runtime.dll"), "runtime assembly"));
    std::vector<std::uint8_t> sc_bytes;
    JAGE_CHECK(p::read_file(p::join(jage::ui::engine_font_directory(), "NotoSansSC-Regular.otf"), sc_bytes) && sc_bytes.size() > 5000000);
    JAGE_CHECK(p::write_file(p::join(runtime, "fonts/NotoSansSC-Regular.otf"), sc_bytes));
    std::vector<std::uint8_t> roboto_bytes;
    JAGE_CHECK(p::read_file(p::join(jage::ui::engine_font_directory(), "Roboto-Regular.ttf"), roboto_bytes));
    JAGE_CHECK(p::write_file(p::join(runtime, "fonts/Roboto-Regular.ttf"), roboto_bytes));
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    b::BuildResult r;
    const bool ok = b::build_project(o, r, error);
    if (!ok) std::printf("    stub build failed: %s\n", error.c_str());
    JAGE_CHECK(ok);
    if (ok) {
        std::vector<std::uint8_t> shipped;
        JAGE_CHECK(p::read_file(p::join(b::layout_directory(o.out), "fonts/NotoSansSC-Regular.otf"), shipped) && shipped == sc_bytes);
        JAGE_CHECK(std::any_of(r.notes.begin(), r.notes.end(), [](const std::string& n) {
            return n == "fonts: ships the whole NotoSansSC-Regular.otf: this executable holds no font subsetter";
        }));
    }
    (void)p::remove_directory(dir);
}
