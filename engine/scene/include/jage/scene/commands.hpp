#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/scene/document.hpp"

namespace jage::scene {

// Every mutation is a typed command: data with target ids and a payload, applied through one document API.

enum class CommandType : std::uint8_t {
    CreateEntity, DestroyEntity, Reparent, Rename, SetComponent, RemoveComponent, SetProperty,
    SetSingleton, RemoveSingleton, InstantiatePrefab, SetOverride, ClearOverride, ReorderComponents, SetBounds, Batch
};
[[nodiscard]] std::string_view command_name(CommandType t) noexcept;
[[nodiscard]] bool parse_command_name(std::string_view s, CommandType& out) noexcept;

struct Command {
    CommandType type = CommandType::Batch;
    LocalId target;                    // the entity (or the parent for CreateEntity)
    std::string name;                  // component type, singleton type, entity name, property path, prefab path
    core::json::Value payload;         // the value, the subtree, the override value, ...
    LocalId parent;                    // Reparent: new parent; CreateEntity: parent
    std::uint32_t index = 0;           // Reparent: position; CreateEntity: position
    std::uint64_t stable = 0;          // CreateEntity: stable id (0: new)
    std::vector<Command> batch;        // Batch: the composite
    bool as_is = false;                // the value or subtree goes in as it stands, unread: what a document held before
    std::uint32_t version = 0;         // of a recorded or held value: the version it is of without "$v" (SetProperty: its component's); 0: a given one, of today's
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] static bool from_json(const core::json::Value& v, Command& out, std::string& error);
};

// Whether batch `wide` sets every field batch `narrow` sets, and more: a drag that began to write another field.
[[nodiscard]] bool covers(const Command& wide, const Command& narrow);
// Builders. A value without "$v" is of its type's current version.
[[nodiscard]] Command cmd_create(std::string_view name, LocalId parent, std::uint32_t index = 0xFFFFFFFFu, LocalId id = {});
[[nodiscard]] Command cmd_destroy(LocalId id);
[[nodiscard]] Command cmd_reparent(LocalId id, LocalId parent, std::uint32_t index);
[[nodiscard]] Command cmd_rename(LocalId id, std::string_view name);
[[nodiscard]] Command cmd_set_component(LocalId id, std::string_view type, core::json::Value value);
[[nodiscard]] Command cmd_remove_component(LocalId id, std::string_view type);
[[nodiscard]] Command cmd_set_property(LocalId id, std::string_view type, std::string_view field, core::json::Value value);  // field: dotted path
[[nodiscard]] Command cmd_set_singleton(std::string_view type, core::json::Value value);
[[nodiscard]] Command cmd_remove_singleton(std::string_view type);
[[nodiscard]] Command cmd_instantiate_prefab(std::string_view name, std::string_view prefab_path, LocalId parent, std::uint32_t index = 0xFFFFFFFFu);
[[nodiscard]] Command cmd_set_override(LocalId instance, std::string_view path, core::json::Value value);
[[nodiscard]] Command cmd_clear_override(LocalId instance, std::string_view path);
// The same for a value a document holds: without "$v" it is of the first version, as in its file.
[[nodiscard]] Command cmd_put_component(LocalId id, std::string_view type, core::json::Value value);
[[nodiscard]] Command cmd_put_override(LocalId instance, std::string_view path, core::json::Value value);
[[nodiscard]] Command cmd_reorder_components(LocalId id, std::vector<std::string> order);
// A chunk document's bounds; unset ones take them off.
[[nodiscard]] Command cmd_set_bounds(const ChunkBounds& bounds);
[[nodiscard]] Command cmd_batch(std::vector<Command> commands);
// What a command keeps in memory, itself and the strings, elements and members of its JSON and its batch: an undo step counts by it.
[[nodiscard]] std::size_t held_bytes(const Command& command) noexcept;

struct Result {
    bool ok = false;
    std::string reason;      // named reason on refusal
    Command inverse;         // the command that undoes it
    Command resolved;        // the command with every assigned id and stable id filled in: what the journal and the session record
    LocalId created;         // CreateEntity and InstantiatePrefab: the new entity
    std::string warning;     // an undo or redo that went through but left its files behind (UndoEffect), named
    bool kept = false;       // an undo or redo that was refused: the step is where it was
    bool partial = false;    // a refused Batch whose changes did not all go back: `inverse` is what is left to undo, `resolved` what stands
    bool running = false;    // an undo or redo whose files change beside the frame: the document follows when they are done
};

// Applies one command and returns its inverse; a Batch is atomic.
[[nodiscard]] Result apply(Document& doc, const Command& command);

// Work outside the document that an undo step carries, such as files a command wrote: it runs after the document side of the step went through.
struct StepTouch;
class UndoEffect {
public:
    virtual ~UndoEffect() = default;
    [[nodiscard]] virtual bool undo(std::string& error) = 0;
    [[nodiscard]] virtual bool redo(std::string& error) = 0;
    [[nodiscard]] virtual bool leads() const noexcept { return false; }  // true: it runs before the document side, and its refusal leaves the step as it is
    [[nodiscard]] virtual bool spent() const noexcept { return false; }  // after a refusal: it can never pass, so the step leaves the history instead of standing before the older ones
    // Starts the outside part of a leading effect beside the frame and calls `then` when it is done; false: undo or redo runs it itself.
    [[nodiscard]] virtual bool begin(bool redo, std::function<void()> then) { (void)redo; (void)then; return false; }
    // The same in parts, for a step of several effects: whether the outside part can run ahead of the step, and whether it is long enough to;
    // `ready` hears if it did, and end_ahead follows the step: what did not turn with it goes back.
    enum class Ahead : std::uint8_t { Never, Able, Wanted };
    [[nodiscard]] virtual Ahead ahead() const noexcept { return Ahead::Never; }
    virtual void start_ahead(bool redo, std::function<void(bool done)> ready) { (void)redo; ready(false); }
    virtual void end_ahead(bool redo) { (void)redo; }
    [[nodiscard]] virtual bool with_drag() const noexcept { return !writes_outside(); }  // false: Escape in a drag leaves the step, its files changed meanwhile
    [[nodiscard]] virtual bool writes_outside() const noexcept { return true; }  // false: it only follows the document (a selection)
    [[nodiscard]] virtual std::string_view title() const noexcept { return {}; }  // names a step of the view alone ("Show All"): no document changes with it
    virtual void touches(StepTouch& touch) const { (void)touch; }
    [[nodiscard]] virtual std::size_t bytes() const noexcept { return 0; }  // what it keeps in memory beside its object, counted against the owner's limit
};

// Several as one, in the order they were made.
[[nodiscard]] std::shared_ptr<UndoEffect> joined_effects(std::vector<std::shared_ptr<UndoEffect>> parts);

// What an undo step touches, as keys of its document: an entity's id, "#" and a singleton's type. `changed` by it or its undo, `destroyed` by
// either, `used` as a parent; `outside`: its effect writes files, which no other such step may pass.
struct StepTouch {
    std::vector<std::string> changed, destroyed, used;
    std::vector<std::uint64_t> view;  // what a step of the view alone changed, one number in every document
    std::vector<std::string> documents;  // others than its own whose fields the turn changes: a closed one is opened for it
    bool outside = false, apart = false;  // apart: no part of the drag it was made in
    void add(const Command& command);
    // Undoing this step before `later`, which came after it, gives what undoing both in order gives.
    [[nodiscard]] bool independent_of(const StepTouch& later, std::string& shared) const;
};

// Undo per document; `merge` folds consecutive SetProperty commands on one target and field, or batches of them on the same fields (solo mode only).
class UndoStack {
public:
    explicit UndoStack(Document& doc) : doc_(doc) {}
    [[nodiscard]] Result apply(const Command& command, bool merge = false, std::shared_ptr<UndoEffect> effect = nullptr);
    // A step another history made here: what can be redone here stays when nothing of it touches the same.
    [[nodiscard]] Result apply_beside(const Command& command, std::shared_ptr<UndoEffect> effect);
    [[nodiscard]] Result undo();   // refused with a named reason when the inverse no longer applies
    [[nodiscard]] Result redo();
    [[nodiscard]] std::size_t undo_count() const noexcept { return undo_.size(); }
    [[nodiscard]] std::size_t redo_count() const noexcept { return redo_.size(); }
    [[nodiscard]] std::uint64_t sequence() const noexcept { return sequence_; }
    void set_journal(std::string_view file);
    void move_journal(std::string_view file);  // the document got another name: what the journal holds goes along
    // A save of a copy: the journal goes on meanwhile, and once it is saved holds only what came after the copy.
    void begin_save();
    void end_save(bool saved);
    void restart_journal();  // the document's files hold its edits now: the journal begins again with the next one
    [[nodiscard]] std::string_view journal() const noexcept JAGE_LIFETIMEBOUND { return journal_; }
    void clear() { undo_.clear(); redo_.clear(); undo_bytes_ = 0; redo_bytes_ = 0; }
    void clear_redo() { redo_.clear(); redo_bytes_ = 0; }
    void drop_newest_redo() { if (!redo_.empty()) { redo_bytes_ -= redo_.back().bytes; redo_.pop_back(); } }
    bool drop_redo(std::uint64_t step);  // the undone step of that id (step_id), wherever it lies; false when none has it
    // What the steps keep in memory: each one's command and inverse by their JSON, its side and what its effects report.
    [[nodiscard]] std::size_t undo_bytes() const noexcept { return undo_bytes_; }
    [[nodiscard]] std::size_t redo_bytes() const noexcept { return redo_bytes_; }
    // The owner's limit takes the oldest undo step for good. dropped() counts those: with undo_count() it is a place that stays.
    void drop_oldest() noexcept;
    // Past kMostSteps a new step takes the oldest, unless the owner does that itself (one history over several stacks).
    static constexpr std::size_t kMostSteps = 10000;
    void leave_drops_to_owner() noexcept { owner_drops_ = true; }
    [[nodiscard]] std::size_t dropped() const noexcept { return dropped_; }
    // Counts every new undo step, a merge none.
    [[nodiscard]] std::size_t steps_made() const noexcept { return steps_made_; }
    // Every step's number in the process for good: a merge, an undo and a redo keep it, a newer step has a higher one. Zero: no such step.
    [[nodiscard]] std::uint64_t step_id(bool redo, std::size_t from_top) const noexcept;
    [[nodiscard]] static std::uint64_t last_step_id() noexcept;  // of all histories
    // From the same numbers: the step's own, or a higher one since a merge or a join changed what it does.
    [[nodiscard]] std::uint64_t step_changed(bool redo, std::size_t from_top) const noexcept;
    // Called after every new step, which ends what could be redone here: its owner ends what follows it in another history.
    void on_step(std::function<void()> made) { made_ = std::move(made); }
    // The newest `count` undo steps as one, whose command and inverse are the batches of theirs.
    void join(std::size_t count);
    // Before a join: of the newest `count` undo steps an older leading effect may take a newer one into itself (two writes of one file become
    // one); `absorbs` answers true when it did, and the newer step goes on without that effect.
    void absorb_leads(std::size_t count, const std::function<bool(UndoEffect& older, UndoEffect& newer)>& absorbs);
    [[nodiscard]] std::shared_ptr<UndoEffect> next_lead(bool redo, std::size_t from_top = 0) const {
        const std::deque<Entry>& s = redo ? redo_ : undo_;
        return from_top >= s.size() ? nullptr : s[s.size() - 1 - from_top].lead;
    }
    [[nodiscard]] std::shared_ptr<UndoEffect> newest_effect() const { return undo_.empty() ? nullptr : undo_.back().effect; }
    [[nodiscard]] std::string_view step_title(bool redo, std::size_t from_top) const noexcept JAGE_LIFETIMEBOUND;  // of a step of the view alone, else empty
    [[nodiscard]] bool next_changes_document(bool redo) const;  // false for a step of effects alone, whose command is an empty batch
    // Who edits: each step keeps the text `side` names when it is made, and a merge folds only into a step of the same side. Null: nobody.
    void set_side(const std::string* side) noexcept { side_ = side; }
    // A step of the undo or the redo stack, counted from the newest.
    [[nodiscard]] std::string_view step_side(bool redo, std::size_t from_top) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::string_view step_name(bool redo, std::size_t from_top) const noexcept;  // its command's
    // The newest undo step sets this component whole, as a part of its batch: an edit that merges into it has to do the same.
    [[nodiscard]] bool newest_sets_whole(LocalId target, std::string_view component) const noexcept;
    void step_touch(bool redo, std::size_t from_top, StepTouch& out) const;
    // The steps at these places become the newest, in their order; the ones they pass must be independent of them.
    void raise(bool redo, std::vector<std::size_t> from_top);
private:
    struct Entry { Command command, inverse; std::shared_ptr<UndoEffect> lead, effect; std::string side; std::uint64_t id = 0, changed = id; std::size_t bytes = 0; };  // lead: the effects that run before the document
    [[nodiscard]] static std::size_t held(const Entry& e) noexcept;
    void recount(Entry& undo_step) noexcept;  // a step of undo_ that is new or changed
    [[nodiscard]] Result turn(std::deque<Entry>& from, std::deque<Entry>& to, bool redo);
    const std::string* side_ = nullptr;
    std::function<void()> made_;
    Document& doc_;
    std::deque<Entry> undo_, redo_;
    std::size_t undo_bytes_ = 0, redo_bytes_ = 0, steps_made_ = 0, dropped_ = 0;
    bool owner_drops_ = false;
    std::uint64_t sequence_ = 0;
    struct Journal;  // its file's writes, in order, on a background job while a pool runs: no edit waits for the disk
    void note(const Command& command);
    std::string journal_;
    std::shared_ptr<Journal> journal_file_;
    std::uint64_t journal_bytes_ = 0;
    bool saving_ = false;
    std::string since_save_;  // the entries since begin_save
};

// Replays a journal (one command JSON per line) onto a document; stops at the first refusal.
[[nodiscard]] bool replay_journal(Document& doc, std::string_view file, std::size_t& applied, std::string& error);

}  // namespace jage::scene
