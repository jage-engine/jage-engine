#include <map>
#include <mutex>

#include "package_internal.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/process.hpp"

namespace jage::build {
namespace {

constexpr std::string_view kLacks = "this engine lacks its part ";

class TenthsOnTheDiagnosticLine final : public ProgressSink {
public:
    explicit TenthsOnTheDiagnosticLine(std::string_view part) : part_(part) {}
    bool report(std::string_view step, std::uint64_t done, std::uint64_t total) override {
        if (!step.starts_with("download") || total == 0) return true;
        const int tenth = static_cast<int>(done * 10 / total);
        if (tenth <= shown_) return true;
        shown_ = tenth;
        core::emit(core::Severity::Info, "engine-part", part_ + ": " + std::to_string(tenth * 10) + " % of " + download_size(total));
        return true;
    }

private:
    std::string part_;
    int shown_ = 0;
};

}  // namespace

std::unique_ptr<ProgressSink> detail::download_tenths(std::string_view name) { return std::make_unique<TenthsOnTheDiagnosticLine>(name); }

std::string missing_part_text(const EnginePart& part) { return missing_part_text(part.name, engine_part_purpose(part.name), part.download); }
std::string missing_part_text(std::string_view part, std::string_view purpose, std::uint64_t download) {
    return std::string(kLacks) + std::string(part) + " (" + std::string(purpose) + "), a download of " + download_size(download);
}

std::string missing_part_of(std::string_view text) {
    const std::size_t at = text.find(kLacks);
    if (at == std::string_view::npos) return {};
    text.remove_prefix(at + kLacks.size());
    return std::string(text.substr(0, text.find(' ')));
}

std::string part_repair(std::string_view part) {
    const std::string app = engine_app(engine_root_directory());
    return app.empty() ? "jage engine part install " + std::string(part) : detail::app_repair(app);
}

bool fetch_part_for_command(std::string_view part, std::string& error) {
    static std::mutex mutex;
    static std::map<std::string, std::string, std::less<>> refused;
    const std::lock_guard lock(mutex);
    error.clear();
    if (const auto it = refused.find(part); it != refused.end()) { error = it->second; return false; }
    EnginePart lacking;
    // another thread or process may have brought it since the caller looked
    if (!running_engine_lacks(part, lacking)) return running_engine_has(part);
    // an MCP call writes no engine folder on the side
    if (std::string mode; platform::confined() || (platform::get_env(std::string(kEnginePartsVariable), mode) && mode == "ask")) {
        error = missing_part_text(lacking) + ": jage engine part install " + lacking.name + " fetches it";
        return false;
    }
    core::emit(core::Severity::Info, "engine-part", missing_part_text(lacking) + ": fetching it once");
    TenthsOnTheDiagnosticLine progress(part);
    EnginePartOptions o;
    o.part = std::string(part);
    o.progress = &progress;
    EnginePartResult r;
    if (!install_engine_part(o, r, error)) { refused.emplace(std::string(part), error); return false; }
    core::emit(core::Severity::Info, "engine-part", r.part.name + " is installed" + (r.from.empty() ? std::string() : " from " + r.from));
    return true;
}

}  // namespace jage::build
