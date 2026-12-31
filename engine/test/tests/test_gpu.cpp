#include <string>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/gpu.hpp"
#include "jage/test/test.hpp"

namespace t = jage::test;

namespace {

// The counts of each run in order; the last repeats.
struct Runs {
    std::vector<t::GpuRun> counts;
    int calls = 0;
    t::GpuRun operator()() {
        const std::size_t i = static_cast<std::size_t>(calls) < counts.size() ? static_cast<std::size_t>(calls) : counts.size() - 1;
        ++calls;
        return counts[i];
    }
};

}  // namespace

JAGE_TEST(gpu, a_clean_run_is_not_repeated) {
    Runs r{{{0, 0}}};
    std::vector<std::string> lines;
    const t::GpuVerdict v = t::judge_gpu(std::ref(r), [&](std::string_view l) { lines.emplace_back(l); });
    JAGE_CHECK(!v.failed && !v.retried && r.calls == 1 && lines.empty());
}

JAGE_TEST(gpu, failures_that_all_name_the_gpus_recovery_run_the_work_once_more_for_any_number_of_buffers) {
    for (const std::uint64_t buffers : {std::uint64_t{2}, std::uint64_t{120}, std::uint64_t{1024}}) {
        Runs r{{{buffers, buffers}, {0, 0}}};
        std::vector<std::string> lines;
        const t::GpuVerdict v = t::judge_gpu(std::ref(r), [&](std::string_view l) { lines.emplace_back(l); });
        JAGE_CHECK(!v.failed && v.retried && r.calls == 2 && lines.size() == 1 && lines[0].find(std::to_string(buffers) + " command buffers failed") != std::string::npos);
    }
}

JAGE_TEST(gpu, one_failure_of_another_kind_or_a_second_failure_fails) {
    Runs mixed{{{120, 119}, {0, 0}}};
    const t::GpuVerdict a = t::judge_gpu(std::ref(mixed), [](std::string_view) {});
    JAGE_CHECK(a.failed && !a.retried && mixed.calls == 1);
    Runs again{{{3, 3}, {1, 1}}};
    const t::GpuVerdict b = t::judge_gpu(std::ref(again), [](std::string_view) {});
    JAGE_CHECK(b.failed && b.retried && again.calls == 2);
    Runs own{{{1, 0}}};
    const t::GpuVerdict c = t::judge_gpu(std::ref(own), [](std::string_view) {});
    JAGE_CHECK(c.failed && !c.retried && own.calls == 1);
}

JAGE_TEST(device_child, missing_device_outcome) {
    std::string flag;
    if (!jage::platform::get_env("JAGE_DEVICE_CHILD", flag) || flag != "1") return;
    (void)t::require_graphics_device(false, "unit check");
}

JAGE_TEST(gpu, require_graphics_device_fails_when_declared_and_prints_skip_when_hidden) {
    JAGE_CHECK(t::require_graphics_device(true, "available check"));
    const std::string exe = jage::platform::executable_path();
    const std::string_view args[] = {"device_child"};
    // Hidden: prints the standard skip line and passes
    {
        jage::platform::ProcessResult res;
        const std::vector<std::pair<std::string, std::string>> env = {
            {"JAGE_DEVICE_CHILD", "1"},
            {"JAGE_RHI_NO_NATIVE_DEVICE", "1"},
        };
        JAGE_CHECK(jage::platform::run_process(jage::platform::ProgramClass::Engine, exe, args, res, {}, env));
        JAGE_CHECK(res.exit_code == 0 && res.stdout_text.find("no graphics device: unit check is not checked") != std::string::npos);
    }
    // Declared: fails with the standard line
    {
        jage::platform::ProcessResult res;
        const std::vector<std::pair<std::string, std::string>> env = {
            {"JAGE_DEVICE_CHILD", "1"},
            {"JAGE_RHI_NO_NATIVE_DEVICE", "0"},
            {"JAGE_REQUIRE_VULKAN", "1"},
        };
        JAGE_CHECK(jage::platform::run_process(jage::platform::ProgramClass::Engine, exe, args, res, {}, env));
        JAGE_CHECK(res.exit_code == 1 && res.stdout_text.find("a graphics device is declared on this machine and none was made") != std::string::npos);
    }
}
