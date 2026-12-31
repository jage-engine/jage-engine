#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace jage::build::detail {
// Finished bytes a build puts down on disk while a player runs, so the waiting process does not hold them (manual 28, "Precompiled shaders").
class ParkedFiles {
public:
    explicit ParkedFiles(std::string_view cache) : cache_(cache) {}  // the project's cache/build
    ~ParkedFiles();
    ParkedFiles(const ParkedFiles&) = delete;
    ParkedFiles& operator=(const ParkedFiles&) = delete;
    // `bytes` go to a file, its path in `file`, and are freed; false with `error` when the file did not write, the bytes kept.
    [[nodiscard]] bool park(std::vector<std::uint8_t>& bytes, std::string& file, std::string& error);

private:
    std::string cache_, dir_;
    std::uint32_t next_ = 0;
};
}  // namespace jage::build::detail
