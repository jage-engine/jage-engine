#include "jage/test/project.hpp"

#include <cstdint>
#include <vector>

#include "jage/platform/file.hpp"

namespace jage::test {

namespace p = jage::platform;

bool project_copy_skips(std::string_view name, bool directory) noexcept {
    if (directory) return name == "cache" || name == "builds" || name == "bin" || name == "obj";
    if (name == ".holds.lock" || (name.starts_with(".hold-") && name.ends_with(".lock"))) return true;
    return name.starts_with(".jage-probe-") || name.find(".tmp-") != std::string_view::npos;
}

bool copy_project(std::string_view from, std::string_view to, std::string& error) {
    std::vector<p::FileInfo> entries;
    if (!p::create_directories(to)) {
        error = "cannot create " + std::string(to);
        return false;
    }
    if (!p::list_directory(from, entries)) {
        error = "cannot list " + std::string(from);
        return false;
    }
    for (const p::FileInfo& e : entries) {
        if (project_copy_skips(e.name, e.directory)) continue;
        const std::string src = p::join(from, e.name);
        const std::string dst = p::join(to, e.name);
        if (e.directory) {
            if (!copy_project(src, dst, error)) return false;
            continue;
        }
        std::vector<std::uint8_t> bytes;
        if (!p::read_file(src, bytes) || !p::write_file(dst, bytes)) {
            error = "cannot copy " + src;
            return false;
        }
    }
    return true;
}

}  // namespace jage::test
