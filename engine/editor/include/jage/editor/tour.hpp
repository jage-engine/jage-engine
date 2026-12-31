#pragma once
// The first start's tour and the panels' manual chapters (manual 14, "The tour"): share/jage/editor/tour.json, the per-user state, tour.*.
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/templates.hpp"

namespace jage::editor {

// One step: its anchor (an element or a panel id), title, text, what moves it on (next, play, stop, edit) and the panel it shows first.
struct TourStep {
    std::string anchor, title, text, advance = "next", show;
};

// tour.json (format jage-tour, version 1): the steps and the manual chapter of each panel's "?" button.
struct TourData {
    std::vector<TourStep> steps;
    std::vector<std::pair<std::string, int>> chapters;
};

// A file or folder below share/jage of an installed engine or a build tree; empty when there is none.
[[nodiscard]] std::string share_path(std::string_view relative);
// share/jage/editor/tour.json; empty when there is none.
[[nodiscard]] std::string tour_file();
[[nodiscard]] bool read_tour(std::string_view file, TourData& out, std::string& error);
// This engine's tour.json, read once; null without one (a malformed file gives one warning).
[[nodiscard]] const TourData* tour_data();
// The chapter a panel's "?" opens; 0 when the panel has none.
[[nodiscard]] int panel_chapter(std::string_view panel);

// What the editor keeps per user and not per project: <user data>/JAGE/editor-state.json, or the file JAGE_EDITOR_STATE names.
class UserState {
public:
    struct Tour {
        bool known = false;  // the file has a tour member: the tour started once
        bool done = false;
        int step = 0;
        std::string title;  // the step's title, which finds it again in another project's list
    };
    [[nodiscard]] static std::string file();
    // A missing file is an empty state; one that does not parse is replaced at the next save.
    [[nodiscard]] bool load(std::string& error);
    [[nodiscard]] bool save(std::string& error) const;
    [[nodiscard]] Tour tour() const;
    void set_tour(const Tour& t);
    [[nodiscard]] std::string ide() const;  // the code editor of a user from before editor-preferences.json, "auto" when none is stored
    // The projects opened last, newest first, at most twelve, and the folder the start view made one in.
    struct Recent {
        std::string folder, name;
    };
    [[nodiscard]] std::vector<Recent> recent() const;
    void add_recent(std::string_view folder, std::string_view name);
    [[nodiscard]] std::string projects_folder() const;
    void set_projects_folder(std::string_view folder);
    [[nodiscard]] PictureOptions pictures() const;
    void set_pictures(const PictureOptions& p);
    static constexpr std::size_t kLeastUndoMegabytes = 64, kMostUndoMegabytes = 65536;
    [[nodiscard]] std::size_t undo_megabytes() const;  // Session::kUndoMegabytes when none is stored
    void set_undo_megabytes(std::size_t megabytes);
private:
    core::json::Value doc_ = core::json::Value(core::json::Object{});
};

// The session's steps: tour.json's, with up to three of the project's template after step 3.
[[nodiscard]] std::vector<TourStep> tour_steps(Session& s);
// `base` with up to three of a template's own steps after its step 3.
[[nodiscard]] std::vector<TourStep> tour_steps_with(const std::vector<TourStep>& base, const std::vector<TemplateTourStep>& own);

// The tour as the shell and tour.status show it; `step` counts from 1.
struct TourView {
    bool active = false, done = false;
    int step = 0, count = 0;
    TourStep current;
    std::uint64_t revision = 0;  // moves with every change of the step
    bool this_session = false;   // started or moved by this session, not only read from the user's file
};
// The user's stored tour as this session read it.
[[nodiscard]] UserState::Tour tour_user_state(Session& s);
// Advances a step that waits for play mode, its end or an edit, and returns the state.
[[nodiscard]] TourView tour_observe(Session& s);
// Starts the tour at step 1, or with `resume` at the step a running tour stands at; false with the reason.
[[nodiscard]] bool tour_start(Session& s, bool resume, std::string& error);
// A windowed run a person started shows the tour until it was finished or skipped once.
[[nodiscard]] bool tour_starts_by_itself(bool persons_run, bool headless, const UserState::Tour& state);

// The Help menu's chapters beside "Manual" (help.manual chapter=<n>), and the folder of this engine's manual pages (empty without one).
// A Help menu row: a guide of the documentation portal by its id, else a manual chapter.
struct HelpEntry {
    std::string_view title;
    int chapter = 0;
    std::string_view guide;
};
[[nodiscard]] std::span<const HelpEntry> help_menu_entries() noexcept;
[[nodiscard]] std::string manual_pages_folder();

}  // namespace jage::editor
