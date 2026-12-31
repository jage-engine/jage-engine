#include "parked_files.hpp"

#include <charconv>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::detail {
namespace {
constexpr std::string_view kFolder = "parked-";

// a folder whose process has ended is a killed build's
void sweep(const std::string& cache) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(cache, entries)) return;
    for (const platform::FileInfo& e : entries) {
        const std::string_view name = e.name;
        std::uint32_t pid = 0;
        if (!e.directory || e.link || !name.starts_with(kFolder)) continue;
        const std::string_view digits = name.substr(kFolder.size());
        const auto [end, status] = std::from_chars(digits.data(), digits.data() + digits.size(), pid);
        if (status == std::errc() && end == digits.data() + digits.size() && !platform::process_alive(pid)) (void)platform::remove_directory(platform::join(cache, name));
    }
}
}  // namespace

ParkedFiles::~ParkedFiles() {
    if (!dir_.empty()) (void)platform::remove_directory(dir_);
}

bool ParkedFiles::park(std::vector<std::uint8_t>& bytes, std::string& file, std::string& error) {
    if (dir_.empty()) {
        sweep(cache_);
        dir_ = platform::join(cache_, std::string(kFolder) + std::to_string(platform::current_process_id()));
    }
    const std::string path = platform::join(dir_, std::to_string(next_));
    if (!platform::create_directories(dir_) || !platform::write_file(path, bytes)) { error = "cannot write " + path; return false; }
    ++next_;
    file = path;
    std::vector<std::uint8_t>().swap(bytes);
    return true;
}
}  // namespace jage::build::detail
