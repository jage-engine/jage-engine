#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/terrain/edit.hpp"

// Pending sculpt, paint and holes files not on disk yet (manual 42, "Writes behind the frame").
namespace jage::terrain {

enum class TileRead : std::uint8_t { Present = 0, Absent = 1, Error = 2 };

[[nodiscard]] TileRead read_tile_file_state(const std::string& path, std::vector<std::uint8_t>& out);
[[nodiscard]] bool read_tile_file(const std::string& path, std::vector<std::uint8_t>& out);
[[nodiscard]] bool tile_file_exists(const std::string& path);
// Key stamp for the same state that read_tile_file reads: pending write id or disk size and time.
[[nodiscard]] bool tile_file_stamp(const std::string& path, std::string& out);
// True when any pending tile write is visible (below `folder` when non-empty).
[[nodiscard]] bool has_pending_tile_files(std::string_view folder = {});

// write_edit split into prepare (on caller thread) and commit (on any thread, checking disk against `before`).
class FileWrites {
public:
    struct File {
        std::string path, staged;
        std::shared_ptr<const std::vector<std::uint8_t>> before, after;
        bool had_file = false, has_file = false;
    };
    [[nodiscard]] bool prepare(const StrokeEdit& edit, bool after, std::string& error, const platform::ResolvedRoot* root = nullptr);
    // Compares disk against `before` unless `overwrite`, then replaces all files or restores all on failure.
    [[nodiscard]] bool commit(std::string& error, bool overwrite = false, std::vector<std::string>* changed_outside = nullptr);
    void show();
    void hide() noexcept;
    [[nodiscard]] const std::vector<File>& files() const noexcept JAGE_LIFETIMEBOUND { return files_; }
    [[nodiscard]] std::size_t approx_bytes() const noexcept;
    FileWrites() = default;
    ~FileWrites() { hide(); }
    FileWrites(const FileWrites&) = delete;
    FileWrites& operator=(const FileWrites&) = delete;

private:
    std::vector<File> files_;
    std::uint64_t shown_ = 0;
};

}  // namespace jage::terrain
