// A program without the shader compiler draws the canvas from the compiled canvas set jage-shaderc wrote (manual 13, "Canvas shaders").
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shaders/target.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/canvas_requests.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/text_layout.hpp"

namespace sh = jage::shaders;
namespace p = jage::platform;
namespace ui = jage::ui;

namespace {
constexpr std::uint32_t kWidth = 320, kHeight = 240;
const std::string kMarkup = std::string(JAGE_UI_FIXTURES) + "/controls.uxml";
const std::string kFont = std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf";

std::vector<std::string> split_targets(std::string_view list) {
    std::vector<std::string> out;
    while (!list.empty()) {
        const std::size_t comma = list.find(',');
        out.emplace_back(list.substr(0, comma));
        list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1);
    }
    return out;
}

// The files of a folder and below, as relative path and bytes.
bool read_tree(const std::string& root, const std::string& rel, std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& out) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(rel.empty() ? root : p::join(root, rel), entries)) return false;
    for (const p::FileInfo& e : entries) {
        const std::string sub = rel.empty() ? e.name : rel + "/" + e.name;
        if (e.directory) { if (!read_tree(root, sub, out)) return false; continue; }
        std::vector<std::uint8_t> bytes;
        if (!p::read_file(p::join(root, sub), bytes)) return false;
        out.emplace_back(sub, std::move(bytes));
    }
    return true;
}
}  // namespace

JAGE_TEST(canvas_precompiled, a_program_without_the_compiler_draws_the_canvas_from_the_set_as_the_compiler_does) {
    JAGE_CHECK(!sh::compiler_available());
    struct Reset {
        ~Reset() { sh::set_precompiled_directory(""); sh::set_engine_library_path(""); }
    } reset;
    const jage::test::TempDir tmp("canvas-precompiled");
    const std::string set = JAGE_CANVAS_SET;
    const std::vector<std::string> targets = split_targets(JAGE_CANVAS_TARGETS);

    // the set is a function of the engine's sources: a second run into another folder with an empty cache writes the same bytes
    std::vector<std::string> args_text{"canvas"};
    for (const std::string& t : targets) { args_text.push_back("--target"); args_text.push_back(t); }
    for (const char* a : {"--library", JAGE_SHADER_LIBRARY_DIR, "--cache"}) args_text.emplace_back(a);
    args_text.push_back(p::join(tmp.path(), "again-cache"));
    args_text.push_back("--out");
    args_text.push_back(p::join(tmp.path(), "again"));
    const std::vector<std::string_view> args(args_text.begin(), args_text.end());
    p::ProcessResult again;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_SHADERC, args, again));
    if (again.exit_code != 0) std::printf("    jage-shaderc: %s%s\n", again.stdout_text.c_str(), again.stderr_text.c_str());
    JAGE_CHECK(again.exit_code == 0);
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> built, rebuilt;
    JAGE_CHECK(read_tree(set, "", built) && read_tree(p::join(tmp.path(), "again"), "", rebuilt));
    JAGE_CHECK(!built.empty() && built == rebuilt);

    // this program reads the set alone: JAGE_SHADER_LIBRARY names a missing folder, so every key comes from the set's library copy
    const std::string cache = p::join(tmp.path(), "cache");
    sh::set_engine_library_path(p::join(set, "library"));
    sh::set_precompiled_directory(set);
    sh::set_cache_directory(cache);
    for (const std::string& name : targets) {
        sh::Target target = sh::Target::Spirv;
        JAGE_CHECK(sh::parse_target(name, target));
        for (const sh::CompileRequest& req : ui::canvas_requests(target)) {
            const sh::CompileResult r = sh::compile(req);
            if (!r.ok) std::printf("    %s %s: %s\n", name.c_str(), req.entry.c_str(), r.diagnostics.c_str());
            JAGE_CHECK(r.ok && r.from_cache && !r.missing);
        }
    }
    JAGE_CHECK(sh::cache_misses() == 0 && !p::exists(sh::missing_requests_file()));
    if (!jage::test::require_native_backend("the draw from the compiled canvas set")) return;

    // the picture the compiler draws: the engine's own `jage ui render`, which alone gets the real library
    const std::string png = p::join(tmp.path(), "compiled.png");
    const std::string font = "Roboto=" + kFont + ":latin,latin-ext,greek,cyrillic";
    const std::string_view render_args[] = {"ui", "render", kMarkup, "--out", png, "--size", "320x240", "--font", font};
    const std::pair<std::string, std::string> env[] = {{"JAGE_SHADER_CACHE", p::join(tmp.path(), "compiler-cache")}, {"JAGE_SHADER_LIBRARY", JAGE_SHADER_LIBRARY_DIR}};
    p::ProcessResult rendered;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI, render_args, rendered, {}, env));
    if (rendered.exit_code != 0) std::printf("    jage ui render: %s%s\n", rendered.stdout_text.c_str(), rendered.stderr_text.c_str());
    JAGE_CHECK(rendered.exit_code == 0);
    jage::assets::Image compiled;
    JAGE_CHECK(jage::assets::load_image_rgba8(png, compiled, "ui"));

    jage::rhi::DeviceDesc dd;
    dd.name = "ui-canvas-precompiled";
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    auto fonts = std::make_shared<ui::FontSet>();
    std::vector<std::uint8_t> bytes;
    std::string error;
    const std::string_view latin[] = {"latin", "latin-ext", "greek", "cyrillic"};
    JAGE_CHECK(p::read_file(kFont, bytes) && ui::load_font_face(*fonts, "Roboto", bytes, latin, 32, error));
    std::string markup;
    JAGE_CHECK(p::read_text(kMarkup, markup));
    const std::string dir(p::parent_path(kMarkup));
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(markup, kMarkup, [&](std::string_view path, std::string& out) { return p::read_text(p::join(dir, std::string(path)), out); }));
    ui::Painter painter(fonts);
    std::vector<std::uint8_t> pixels;
    const bool drawn = ui::render_document_to_image(*dev, doc, painter, kWidth, kHeight, pixels, error);
    if (!drawn) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(drawn);
    dev->wait_idle();
    JAGE_CHECK(sh::cache_misses() == 0 && !p::exists(sh::missing_requests_file()));
    JAGE_CHECK(compiled.width == kWidth && compiled.height == kHeight && pixels == compiled.pixels);
}
