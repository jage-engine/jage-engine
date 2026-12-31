#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"

namespace jage::assets {

// A model's intermediate as one read and one parse made it, for everybody who holds it (manual 10, "Reads of a model file").
struct ParsedModel {
    Model model;
    core::Sha256 hash;        // of the file's bytes, what derive_mesh keys by
    std::uint64_t bytes = 0;  // the file's size
};
// The model an import wrote, read when nobody holds it as the file is now; threads that ask at once wait for one read. Null with the reason.
[[nodiscard]] std::shared_ptr<const ParsedModel> read_model(const AssetRecord& record, std::string& error);
// How often this process read and parsed one.
[[nodiscard]] std::uint64_t model_files_read() noexcept;

// Models several assets are loaded from, held between those loads: as many as there is room for, and the one used last whatever its size.
class KeptModels {
public:
    using Models = std::vector<std::shared_ptr<const ParsedModel>>;
    using Room = std::function<bool(std::uint64_t bytes)>;  // whether files of so many bytes may lie there together
    KeptModels();  // while as much as they hold stays free in the system
    explicit KeptModels(Room room) : room_(std::move(room)) {}
    void keep(const AssetRecord& record, std::shared_ptr<const ParsedModel> model);
    // Reading `record`'s model pushes none out.
    [[nodiscard]] bool fits(const AssetRecord& record);
    // A thread is about to read `record`'s model, which counts as held until `arrived`.
    void expect(const AssetRecord& record);
    // Both in one step: of two threads whose models do not fit together only one gets true.
    [[nodiscard]] bool expect_if_fits(const AssetRecord& record);
    void arrived(std::uint64_t record);
    // `asset`, a mesh or a material, is loaded from a held model.
    [[nodiscard]] bool holds(std::uint64_t asset);
    [[nodiscard]] std::shared_ptr<const ParsedModel> model_of(std::uint64_t asset);
    // The assets loaded from the held models.
    [[nodiscard]] std::vector<std::uint64_t> assets();
    // Every model none of whose assets `wanted` names, out of the set: the caller frees them where it may take its time.
    [[nodiscard]] Models take_unwanted(const std::function<bool(std::uint64_t asset)>& wanted);
    [[nodiscard]] Models take_all();
    [[nodiscard]] bool empty() const noexcept { return count_.load(std::memory_order_acquire) == 0; }

private:
    struct Held {
        std::shared_ptr<const ParsedModel> model;
        std::uint64_t record = 0;
        std::vector<std::uint64_t> assets;  // the ids loaded from it, in order
        std::size_t at = 0;                 // the one found wanted last
    };
    [[nodiscard]] const Held* held_of(std::uint64_t asset) const;
    [[nodiscard]] std::uint64_t held_bytes() const;
    [[nodiscard]] bool fits_locked(const AssetRecord& record, std::uint64_t bytes) const;
    const Room room_;
    std::mutex mutex_;
    std::vector<Held> held_;  // the one used last at the end
    std::map<std::uint64_t, std::uint64_t> expected_;  // by record, its bytes
    std::atomic<std::size_t> count_{0};
};

// While it lives, what this thread reads of models stays for its next read, in `kept` or in a set that ends with it. Inside another scope
// of the thread it changes nothing.
class KeepModels {
public:
    KeepModels();
    explicit KeepModels(KeptModels& kept);
    ~KeepModels();
    KeepModels(const KeepModels&) = delete;
    KeepModels& operator=(const KeepModels&) = delete;

private:
    friend std::shared_ptr<const ParsedModel> read_model(const AssetRecord& record, std::string& error);
    KeptModels own_;
    KeptModels& kept_;
    std::shared_ptr<const ParsedModel> last_;  // whatever it holds: a mesh and its skin are one read
    bool outermost_ = false;
};

}  // namespace jage::assets
