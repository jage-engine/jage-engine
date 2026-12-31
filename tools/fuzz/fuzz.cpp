#include "fuzz.hpp"

#include <cstdlib>
#include <map>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::fuzz {
namespace {

std::vector<Harness>& registry() noexcept {
    static std::vector<Harness> all;
    return all;
}

// Removes the scratch folders of this process when it ends normally.
struct Scratch {
    std::map<std::string, std::string, std::less<>> folders;
    ~Scratch() {
        for (const auto& [name, path] : folders) (void)platform::remove_directory(path);
    }
};

Scratch& scratch() {
    static Scratch s;
    return s;
}

}  // namespace

bool add(const char* name, Run run, Seeds seeds) noexcept {
    registry().push_back(Harness{name, run, seeds});
    return true;
}

const std::vector<Harness>& harnesses() noexcept { return registry(); }

Bytes bytes_of(std::string_view text) { return Bytes(text.begin(), text.end()); }

std::string_view text_of(std::span<const std::uint8_t> bytes) noexcept {
    return bytes.empty() ? std::string_view() : std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void invariant_violated(const char* what, const char* file, int line) noexcept {
    // Fatal is the one severity the default sink prints, and it aborts: the report names the condition and its place for nightly.py
    core::emit(core::Severity::Fatal, "fuzz", std::string("invariant violated: ") + what + " [" + file + ":" + std::to_string(line) + "]");
    std::abort();
}

const std::string& scratch_directory(std::string_view harness) {
    Scratch& s = scratch();
    const auto it = s.folders.find(harness);
    if (it != s.folders.end()) return it->second;
    const std::string name = "jage-fuzz-" + std::string(harness) + "-" + std::to_string(platform::current_process_id());
    std::string path;
#if defined(__linux__)
    // platform::write_file syncs every file it writes, which on a disk costs tens of milliseconds and, with eight jobs, whole seconds: memory-backed folders keep an execution CPU-bound
    path = platform::join("/dev/shm", name);
    (void)platform::remove_directory(path);
    if (!platform::create_directories(path)) path.clear();
#endif
    if (path.empty()) {
        path = platform::join(platform::temp_directory(), name);
        (void)platform::remove_directory(path);
        (void)platform::create_directories(path);
    }
    return s.folders.emplace(std::string(harness), path).first->second;
}

}  // namespace jage::fuzz
