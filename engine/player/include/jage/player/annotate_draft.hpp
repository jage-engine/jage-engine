#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "jage/core/json.hpp"
#include "jage/player/annotate_marks.hpp"

namespace jage::player::annotate {

inline constexpr std::string_view kGameDrafts = "recovery/annotation-game";  // in a project's cache, the running game's

[[nodiscard]] std::uint64_t desk_key(const DraftDesk& desk);  // moves with every change of what a save writes

// A draft on the disk, for the editor's Scene view and the player's overlay: one background job writes the newest state,
// and a program that ended leaves it to the next one (manual 26, "Drafts on the disk").
class DraftCopy {
public:
    struct Left {
        Draft draft;
        core::json::Value view;    // what `follow` was given
        std::uint64_t number = 0;  // of the drafts this copy found
    };
    using Clock = std::int64_t (*)();
    explicit DraftCopy(std::string root, Clock wall_ns = nullptr);  // the folder of every program's copies; a test's clock
    ~DraftCopy();                                                   // writes what is still due and leaves it
    DraftCopy(const DraftCopy&) = delete;
    DraftCopy& operator=(const DraftCopy&) = delete;

    // Every frame: writes a changed draft, or one whose files vanished or could not be written, and takes the copy away once the desk is empty.
    void follow(const DraftDesk& desk, const std::function<core::json::Value()>& view = {});
    void look();  // for what an ended program left; the result comes with take_left
    [[nodiscard]] std::unique_ptr<Left> take_left();  // its folder goes when the next state is safe
    // Before its owner goes, on any thread: writes what is still due; the file and the reason that are in the way, else empty. `state` moves with every change.
    [[nodiscard]] std::function<std::string()> keeper(std::uint64_t& state) const;

private:
    struct Store;
    std::shared_ptr<Store> store_;
    std::uint64_t followed_ = 0;
    std::int64_t looked_ns_ = 0;
};

// What the overlay of an ended host hands to the next one.
struct KeptDraft {
    DraftDesk desk;
    std::unique_ptr<DraftCopy> copy;
};

}  // namespace jage::player::annotate
