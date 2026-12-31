#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/file_transaction.hpp"

namespace jage::editor {

class Session;

// What a command changes outside the scenes, made one undo step (manual 14, "What an undo takes back"): files of the project via
// FileTransaction, project.json and import settings. Without a done() or keep() that answers true the changes go back.
class EditStep {
public:
    // `join`: steps of one control under one name in one press of the window are one step, as a slider's.
    EditStep(Session& session, std::string title, std::string join = {});
    ~EditStep();
    EditStep(const EditStep&) = delete;
    EditStep& operator=(const EditStep&) = delete;

    // Whether anything may be written now; asked before a caller stages work. The calls below ask it too.
    [[nodiscard]] bool ready(std::string& error) const;
    // `path` is below the project's folder, "assets/..." for an asset; read_as is the disk hash read beforehand (nullopt: must be new).
    [[nodiscard]] bool write(std::string_view path, std::string_view bytes, std::optional<core::ContentHash> read_as, std::string& error);
    [[nodiscard]] bool write_new(std::string_view path, std::string_view bytes, std::string& error);
    [[nodiscard]] bool remove(std::string_view path, std::optional<core::ContentHash> read_as, std::string& error);
    // Commits any queued file edits now through one FileTransaction (rolled back by ~EditStep if done() is not reached).
    [[nodiscard]] bool flush_files(std::string& error);
    // Adopts a FileTransaction already applied on disk for these project-relative paths.
    void adopt(std::shared_ptr<FileTransaction> tx, std::vector<std::string> paths);
    // project.json's settings to change in place; done() saves them, and a change of a document's boot, ship and ship_development flags with them.
    [[nodiscard]] core::json::Value& project();
    // Asked before an asset's import settings or aliases change in the manifest.
    [[nodiscard]] bool import_settings(assets::AssetId id, std::string& error);
    // Called after an undo (false) and a redo (true), for what runs from the changed files.
    void follow(std::function<void(Session&, bool redone)> then);
    // Commits queued files, saves the project when it changed and puts the step on the undo stack; nothing changed is no step.
    [[nodiscard]] bool done(std::string& error);
    // Commits queued files and keeps the changes without pushing an undo step.
    [[nodiscard]] bool keep(std::string& error);

    struct State;

private:
    [[nodiscard]] static bool start_edit_files_job(Session& s, const std::string& title, std::string& error);
    [[nodiscard]] static bool queue_edit_files_beside(Session& s, const std::shared_ptr<State>& owner, std::string title, std::vector<std::string>& touched, State& from, std::string& error);
    std::shared_ptr<State> state_;
};

// A change of the editor's own state that is already made: `turn` takes it back (false) and makes it again (true). It compares before it
// writes: what somebody changed since stays, and it says so.
void step_by(Session& session, std::string title, std::function<void(Session&, bool redone)> turn);

}  // namespace jage::editor
