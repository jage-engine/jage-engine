#include "build_talk.hpp"

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/work.hpp"

namespace jage::build {
namespace {
struct Named { std::string_view stage, text; };
constexpr Named kStages[] = {
    {"bake", "bake the project data"},     {"scan", "read the project"},          {"code", "compile the C# code"},        {"derive", "prepare assets and shaders"}, {"sprites", "pack the sprites"},
    {"glyphs", "draw the letters"},        {"native", "compile to native code"},   {"packs", "pack the content"},            {"streaming", "lay out the worlds"},
    {"symbols", "set the symbols aside"},  {"write", "write the build"},           {"shader_check", "check the shaders"},    {"code_base", "compare with the shipped code"},
    {"sign", "sign"},                      {"notarize", "have it notarised"},      {"staple", "attach the notarisation"},
};
}  // namespace

BuildTalk::BuildTalk(std::FILE* out, double quiet) : out_(out), quiet_(quiet), started_(std::chrono::steady_clock::now()), written_(started_) {
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, [](void* self) { static_cast<BuildTalk*>(self)->breathe(); }, this, breath_))
        core::emit(core::Severity::Warning, "build", "the thread that says a long build still runs did not start");
}

BuildTalk::~BuildTalk() {
    { const std::lock_guard lock(mutex_); over_ = true; }
    changed_.notify_all();
    platform::join_thread(breath_);
}

void BuildTalk::ended(std::string_view stage, double seconds) {
    const auto* named = std::ranges::find(kStages, stage, &Named::stage);
    const std::string text(named != std::end(kStages) ? named->text : stage);
    const std::lock_guard lock(mutex_);
    std::fprintf(out_, "  %-30s %6.1f s\n", text.c_str(), seconds);
    std::fflush(out_);
    written_ = std::chrono::steady_clock::now();
}

void BuildTalk::breathe() {
    const auto quiet = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(quiet_));
    std::unique_lock lock(mutex_);
    while (!changed_.wait_until(lock, written_ + quiet, [this] { return over_; })) {
        const auto now = std::chrono::steady_clock::now();
        if (now < written_ + quiet) continue;
        std::string doing;
        if (const std::vector<core::WorkState> work = core::running_work(); !work.empty()) {
            doing = ", " + work.front().title + (work.front().step.empty() ? "" : ": " + work.front().step);
            if (work.front().total != 0) doing += ", " + std::to_string(work.front().done) + " of " + std::to_string(work.front().total);
        }
        std::fprintf(out_, "  still building, %.0f s so far%s\n", std::chrono::duration<double>(now - started_).count(), doing.c_str());
        std::fflush(out_);
        written_ = now;
    }
}

}  // namespace jage::build
