#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace {
// A folder whose every read takes 20 ms, as on a disk whose files are checked at each open.
class SlowFolder final : public jage::platform::MountedTree {
public:
    explicit SlowFolder(std::string folder) : folder_(std::move(folder)) {}
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        const int at_once = 1 + reading_.fetch_add(1);
        for (int peak = peak_.load(); at_once > peak && !peak_.compare_exchange_weak(peak, at_once);) {}
        jage::platform::sleep_ns(20'000'000);
        const bool ok = jage::platform::read_file(at(relative), out);
        reading_.fetch_sub(1);
        reads_.fetch_add(1);
        return ok;
    }
    bool stat(std::string_view relative, jage::platform::FileInfo& out) const override { return jage::platform::stat(at(relative), out); }
    bool list(std::string_view relative, std::vector<jage::platform::FileInfo>& out) const override { return jage::platform::list_directory(at(relative), out); }
    int peak() const { return peak_.load(); }
    int reads() const { return reads_.load(); }

private:
    std::string at(std::string_view relative) const { return relative.empty() ? folder_ : jage::platform::join(folder_, relative); }
    std::string folder_;
    mutable std::atomic<int> reading_{0}, peak_{0}, reads_{0};
};

// slow-scans <project> <mount> [workers]: what a census player reads of a project before and after its frames, from a slow folder; mount "-": from the folder itself
int slow_scans(const std::string& project, const std::string& mount, const std::string& workers) {
    namespace rn = jage::renderer;
    const bool mounted = mount != "-";
    const auto slow = std::make_shared<const SlowFolder>(project);
    if (mounted) jage::platform::mount(mount, slow);
    const std::string& root = mounted ? mount : project;
    jage::scene::Project opened;
    std::string error;
    if (!opened.open(root, error)) { std::fprintf(stderr, "%s\n", error.c_str()); return 1; }
    if (!workers.empty()) jage::jobs::start(static_cast<unsigned>(std::atoi(workers.c_str())));
    const std::int64_t began = jage::platform::monotonic_ns();
    const bool stencil = rn::project_uses_stencil(root, &opened.settings());
    const std::int64_t answered = jage::platform::monotonic_ns();
    rn::ShaderCensus census;
    rn::scan_census_content(opened, census);
    const std::int64_t scanned = jage::platform::monotonic_ns();
    // what a frame that asks waits at most, with every answer kept and with none
    double longest[2] = {};
    for (int round = 0; round < 2 && !mounted && !workers.empty(); ++round) {
        if (round == 1) (void)jage::platform::remove_file(jage::platform::join(root, "cache/stencil-scan.json"));
        rn::forget_project_stencil_scans();
        for (std::optional<bool> answer; !answer; jage::platform::sleep_ns(1'000'000)) {
            const std::int64_t asked = jage::platform::monotonic_ns();
            answer = rn::project_uses_stencil_async(root);
            longest[round] = std::max(longest[round], static_cast<double>(jage::platform::monotonic_ns() - asked) / 1e6);
        }
    }
    if (!workers.empty()) jage::jobs::stop();
    std::printf("stencil %d water %d reads %d at once %d\n", stencil ? 1 : 0, census.content_components.contains("Water") ? 1 : 0, slow->reads(), slow->peak());
    if (!mounted) std::printf("stencil scan %.0f ms, content scan %.0f ms, longest ask of a frame %.2f ms with the answers kept, %.2f ms with none\n", static_cast<double>(answered - began) / 1e6, static_cast<double>(scanned - answered) / 1e6, longest[0], longest[1]);
    std::fflush(stdout);
    if (mounted) jage::platform::unmount(mount);
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc > 3 && std::string_view(argv[1]) == "slow-scans") return slow_scans(argv[2], argv[3], argc > 4 ? argv[4] : "");
    // the source tree is not above this executable in a module build; the commands a test starts inherit the folder
    if (std::string dir; !jage::platform::get_env("JAGE_RENDERER_REFERENCE_DIR", dir)) (void)jage::platform::set_env("JAGE_RENDERER_REFERENCE_DIR", JAGE_RENDERER_REFS);
    // the suites draw the renderer alone: no linked subsystem attaches itself to their renderers
    jage::renderer::renderer_extensions().clear();
    return jage::test::run(argc, argv);
}
