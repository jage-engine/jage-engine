// Metal's cache folder of a JAGE-owned bundle, and the archives older engines left on a Mac (manual 08, "A Mac keeps no binary archive").
#include "metal_cache.hpp"

#include <algorithm>
#include <unistd.h>
#include <vector>

#include "../common/device_base.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::rhi::metal_cache {

namespace {
bool take(std::string_view& text, std::string_view part) noexcept {
    if (!text.starts_with(part)) return false;
    text.remove_prefix(part.size());
    return true;
}
// "<number>-<number>"
bool take_numbers(std::string_view& text) noexcept {
    for (int i = 0; i < 2; ++i) {
        if (i == 1 && !take(text, "-")) return false;
        const std::size_t digits = std::min(text.find_first_not_of("0123456789"), text.size());
        if (digits == 0) return false;
        text.remove_prefix(digits);
    }
    return true;
}
}  // namespace

bool make_bundle_cache(const std::string& bundle_cache_dir) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::MetalCache, bundle_cache_dir);
    return platform::create_directories(bundle_cache_dir);
}

bool is_left_archive_file(std::string_view name, bool& temporary) noexcept {
    temporary = take(name, ".tmp-load-");
    if (temporary && (!take_numbers(name) || !take(name, "-"))) return false;
    if (!take(name, "pipelines-") || !take_numbers(name)) return false;
    if (name == ".metallib") return true;
    if (temporary) return false;
    if (name == ".keys") return true;
    temporary = true;
    const bool archive = take(name, ".metallib.tmp-");
    if (!archive && !take(name, ".keys.tmp-")) return false;
    return take_numbers(name) && (name.empty() || (archive && name == ".metallib"));
}

std::uint32_t remove_left_archives(const std::string& base) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, base, platform::EngineFolderOnly{});
    std::uint32_t removed = 0;
    for (const std::string_view folder : kArchiveFolders) {
        const std::string dir = platform::join(base, folder);
        std::vector<platform::FileInfo> files;
        if (!platform::list_directory(dir, files)) continue;
        const std::int64_t now = platform::wall_ns();
        for (const platform::FileInfo& f : files) {
            bool temporary = false;
            if (f.directory || f.link || !is_left_archive_file(f.name, temporary)) continue;
            if (temporary && now - f.modified_ns <= kStalePipelineTempNs) continue;  // an older engine beside this one may be at it
            if (platform::remove_file(platform::join(dir, f.name))) ++removed;
        }
        (void)::rmdir(dir.c_str());  // refuses a folder that still holds a file
    }
    return removed;
}

}  // namespace jage::rhi::metal_cache
