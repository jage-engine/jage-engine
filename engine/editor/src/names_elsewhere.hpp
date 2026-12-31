#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/editor/asset_references.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/references.hpp"

// Names of a deleted object where its own scene or world does not reach: other documents, and the tracks of a sequence (manual 14,
// "Names in other files").
namespace jage::editor {

// A row of a SequenceDirector without an object: what of the sequence plays on its binding.
struct SequenceTrack { std::string file, id, type, use; };  // use: "target", "camera", "path", "wait" or "args.<name>"
struct DirectorRow {
    std::string document;
    scene::LocalId director;
    std::string name;  // the director's object
    std::uint64_t sequence = 0;
    std::string binding;
    std::string object;         // the deleted one, where the delete itself emptied the row
    std::string file, problem;  // the sequence's path below the project; why its tracks could not be read
    std::vector<SequenceTrack> tracks;
};
struct OutsideName {
    std::string document, file;  // file: below the project
    scene::NamedField field;
    std::string why;  // why it is left alone; empty when it can be emptied
};
struct NamesFound {
    // An id that fields name and no object has. Without `why` it is certain: this session deleted the object, its scene is saved, and no file,
    // instance or other session's recovery copy has it. `here` is the reason in the open world, whose names answer to its own objects alone.
    struct Nobody {
        std::string why, here;
        bool elsewhere = false;  // a document outside that world has the object: only the world's names of it are dead
    };
    std::string project;  // the folder it was looked for in
    std::string stopped;  // why not every file was looked at; empty when all were
    std::vector<OutsideName> fields;
    std::vector<DirectorRow> rows;
    std::vector<UncheckedFile> unread, unopened;  // of documents that name it; files nobody could open at all
    std::map<std::uint64_t, Nobody> nobody;
    std::map<std::uint64_t, std::uint64_t> gone;  // what this session's deletes took, as others name it, and the deleted object
    std::map<std::string, std::pair<std::unique_ptr<scene::Document>, std::vector<scene::Issue>>> read;  // documents with a field to empty that are not open, as the look read them
};

// After a delete: `gone` are the stable ids nobody in its scene or world has any more, `taken` what they were. The look starts beside the
// frame of a window; without one it runs with the command's answer or at the command's end.
void note_deleted(Session& s, const std::string& document, const std::string& world, const std::map<scene::LocalId, TakenObject>& taken, const std::set<std::uint64_t>& gone);
void look_for_noted_names(Session& s);  // once the command that deleted has made its undo step
void stop_names_look(Session& s);       // the project closes, or the session ends
// The answer of a command that deleted something since `before` (deletes_noted): `elsewhere` says who else names it. In a window it comes later.
[[nodiscard]] std::uint64_t deletes_noted(Session& s);
[[nodiscard]] CommandResult with_names_elsewhere(Session& s, CommandResult r, std::uint64_t before);
[[nodiscard]] CommandResult empty_dead_names_command(Session& s, const CommandArgs& a);
// A command gives objects of `from` new ids in `to` (old id, new one as its text): a name that may mean one is listed with the new id and never emptied.
void note_renamed(Session& s, const std::map<std::uint64_t, std::string>& stables, const std::string& from, const std::string& to);
void note_document_renamed(Session& s, const std::string& was, const std::string& now);
// The ids that these objects answer to with all below them and in their instances, top down: a copy of them gives its own at the same places.
[[nodiscard]] std::vector<std::uint64_t> ids_below(Session& s, const scene::Document& doc, const std::vector<scene::LocalId>& roots);
[[nodiscard]] std::vector<std::uint64_t> ids_below(const scene::PrefabLoader& load, const scene::Document& doc, const std::vector<scene::LocalId>& roots);  // any thread
// Around an undo, a redo or a reload: a delete that it takes back is none of this session's any more, until a redo makes it again.
class DeletesTurn {
public:
    DeletesTurn(Session& s, bool redo);
    ~DeletesTurn();
    DeletesTurn(const DeletesTurn&) = delete;
    DeletesTurn& operator=(const DeletesTurn&) = delete;

private:
    Session& s_;
    bool redo_;
    std::set<std::uint64_t> standing_;
};
[[nodiscard]] core::json::Value named_field_json(const std::string& document, const scene::NamedField& f, const std::string& file = {});

// `not_reached`, `not_whole` and `not_searched` of an answer: where a name of what a command deleted or gave a new id may still stand.
void put_unreached(core::json::Value& value, const UnreachedNames& left);
// In a window: the chunk documents that name one of these objects are read beside the frames, and `command` runs again with `params` once they
// are, a client's in its seat. Nothing when it can go on at once. A client's call also waits for a look at chunks another program changed.
[[nodiscard]] std::optional<CommandResult> read_names_first(Session& s, std::string_view command, core::json::Value params, const std::vector<scene::LocalId>& ids);
void run_waiting_edit(Session& s);  // before the person's next edit or command the one that still waits runs, with what is left to read read here
void look_at_chunks(Session& s);    // beside the frames: which chunk folders of the edited world changed since the index of their names read them

// The files hold the whole document now, and what was deleted in it is given up no more by a close without a save.
void note_saved(Session& s, const OpenDocument& saved);

// The step of the newest delete, which the names it left elsewhere may still join.
struct DeleteStep {
    std::string document;
    std::uint64_t step = 0, world_step = 0;  // world_step 0: no streamed world
    std::set<std::uint64_t> ids;
};
[[nodiscard]] DeleteStep& newest_delete(Session& s);

// Names emptied in documents that do not share the step's history: they go back and forth with it. A document closed since is opened again,
// and a field that was edited since keeps what it has.
class NamesStep final : public scene::UndoEffect {
public:
    struct Part {
        std::string document;
        std::vector<scene::NamedField> fields;
        struct Whole { core::json::Value before, after; };  // an override's value; a removed Joint's, without an after
        std::map<std::pair<scene::LocalId, std::string>, Whole> whole;
        std::map<std::pair<scene::LocalId, std::string>, core::json::Value> lists;  // each list with one of the fields, as this step leaves it
    };
    NamesStep(Session& s, std::vector<Part> parts) : s_(s), parts_(std::move(parts)) {}
    bool undo(std::string& error) override;
    bool redo(std::string& error) override;
    std::size_t bytes() const noexcept override;
    void touches(scene::StepTouch& touch) const override { for (const Part& p : parts_) touch.documents.push_back(p.document); }
    [[nodiscard]] std::size_t emptied() const noexcept;  // fields that the last redo emptied

private:
    [[nodiscard]] OpenDocument* open(const std::string& name);
    void change(OpenDocument& d, scene::Command all);
    Session& s_;
    std::vector<Part> parts_;
};

}  // namespace jage::editor
