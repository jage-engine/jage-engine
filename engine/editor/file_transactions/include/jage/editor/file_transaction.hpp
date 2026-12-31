#pragma once
#include <map>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/kept_store.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

// One edit of a project's files as a whole: planned, checked, journalled, applied or rolled back, undone by comparison
// (manual 14, "File transactions"). It knows files and JSON values, nothing of assets or scenes.
namespace jage::editor {

// One value of a JSON text. Undo puts back this value alone when the file was edited since, so a sibling key or another entry of the
// same list never blocks it. Another name for an entry is a removal and an insertion.
struct ValueChange {
    // "/textures/_BaseMap", an entry of a list by its place "/layers/2", or wherever it stands by a field "/documents/[name=prefabs/Crate]"
    std::string pointer;
    // No value is an absent key or entry, which a null is not: without `before` the change inserts, without `after` it removes.
    std::optional<core::json::Value> before, after;
    std::size_t at = static_cast<std::size_t>(-1);  // where an inserted entry goes in its list, the end at most
};
[[nodiscard]] std::string pointer_part(std::string_view key);                              // a key as one "/part"
[[nodiscard]] std::string entry_part(std::string_view field, std::string_view value);  // an entry as "/[field=value]"
// The change on a document in memory, which a caller makes when the files went through. A value that is neither side any more stays and its pointer goes into `left`.
void apply_values(core::json::Value& doc, std::span<const ValueChange> changes, bool forward, std::vector<std::string>* left = nullptr);
// On the text: only the bytes of the changed values differ afterwards. False when the text is no JSON.
[[nodiscard]] bool apply_values(std::string& text, std::span<const ValueChange> changes, bool forward, std::vector<std::string>* left = nullptr);

// Why a plan or an undo does not go through, per file. `changed`: somebody edited the file since, so a person may choose (OnChange).
struct FileProblem {
    std::string path, reason;
    bool changed = false;
    bool whole = false;  // about the step, not a file: play mode, the lock, the space
};

// What an undo or a redo does with a file somebody edited since the step: nothing at all, the rest without it, or all of it with the
// edited content kept in the step's entry, which the opposite direction brings back.
enum class OnChange : std::uint8_t { Refuse, Leave, Replace };

// A person's answer for a whole undo step: OnChange, or Skip, which leaves all its files as they are and goes on with the steps below it.
enum class FilesChoice : std::uint8_t { Leave, Replace, Skip };

// A state in memory that goes with the files: an open document, the project's settings, the asset manifest. A dirty document is not
// the file beside it: the plan changes the file by its values, the participant changes the document by the same values, both stay theirs.
class FileParticipant {
public:
    virtual ~FileParticipant() = default;
    // Asked before anything changes, for the first run, undo and redo. `changed` when a person edited it since: Leave and Replace then
    // reach turn() as `on_change`.
    [[nodiscard]] virtual std::optional<FileProblem> refuse(bool forward) const = 0;
    // After the files are in place, participants in the plan's order. False with the reason changes nothing here and rolls the files
    // and the participants before it back; the way back is turn() in the other direction and must not fail.
    [[nodiscard]] virtual bool turn(bool forward, OnChange on_change, std::string& error) = 0;
    // What touches nothing of the window's thread (the asset database, its files on disk): on the files' thread before turn(). A false
    // rolls back as turn() does; the way back is turn_beside() in the other direction and must not fail.
    [[nodiscard]] virtual bool turn_beside(bool forward, std::string& error) { (void)forward; (void)error; return true; }
    // True: it keeps nothing of its own step, what it does follows from the files alone. Only then two steps can become one (absorb).
    [[nodiscard]] virtual bool follows_files() const noexcept { return false; }
};

// The steps, in any order, over any number of files; they run as folders, moves, writes, removals. Paths are below the project,
// `write` and `change` name a file where it lies after the moves.
class FilePlan {
public:
    explicit FilePlan(std::string title) : what(std::move(title)) {}
    // The folders a target needs are made by themselves. An undo removes only folders the step made, and only empty ones.
    void make_folder(std::string path);
    void make_new_folder(std::string path);       // refuses when anything has this name, also in other case
    void move(std::string from, std::string to);  // a file or a folder; a taken target refuses the plan
    // A file that exists needs `read_as`, the hash of the bytes the new content was made from; without it the file must be new.
    void write(std::string path, std::string bytes, std::optional<core::ContentHash> read_as = {});
    // The same from a file by its full path, inside the project or outside: a clone where the volume makes one, never read into memory whole.
    void copy(std::string source, std::string path, std::optional<core::ContentHash> read_as = {});
    void change(std::string path, std::vector<ValueChange> values);  // values of a JSON file; all of them must hold `before`
    // A file or a folder: a copy is kept, then it goes. With `read_as` only a file that still holds these bytes.
    void remove(std::string path, std::optional<core::ContentHash> read_as = {});
    void refuse(std::string path, std::string reason);               // what the caller found itself: the plan does not run
    void with(std::shared_ptr<FileParticipant> participant);         // lives as long as the step

    [[nodiscard]] std::size_t weight() const;  // how many steps
    [[nodiscard]] std::vector<std::string> touched(std::string_view folder) const;  // what the steps make, write, move or remove below `folder`, relative to it

    std::string what;    // "Move 38 assets": the name of the entry that keeps the replaced files
    bool beside = false;     // may copy or hash a folder of any size: its undo goes beside the frame like a large one's
    core::json::Value note;  // what the caller took elsewhere and has to give back after a crash: Recovered::note
    bool passing = false;    // no undo step: the entry goes once the files are in place, a crash before that is taken back as ever
    bool replaces = false;   // a link or a read-only file at a target is replaced, as a save does; else it refuses the plan
    bool trash = false;  // what is removed goes to the system's trash as well (FileTransactionHost::trash)

private:
    friend class FileTransaction;
    friend class FileRun;
    struct Step {
        enum class Kind : std::uint8_t { Folder, NewFolder, Move, Write, Copy, Change, Remove } kind;
        std::string path, to, bytes;  // Copy: `to` is the source
        std::optional<core::ContentHash> read_as;
        std::vector<ValueChange> values;
    };
    std::vector<Step> steps_;
    std::vector<FileProblem> refused_;
    std::vector<std::shared_ptr<FileParticipant>> participants_;
};

// Resolves `relative` below `root`, or through a linked project folder when confinement admits the real target.
[[nodiscard]] bool resolve_project_file(const platform::ResolvedRoot& root, std::string_view relative, std::string& out, std::string& error, bool for_write = true, platform::PathRefusal* refusal = nullptr);

struct FileTransactionHost {
    std::shared_ptr<const platform::ResolvedRoot> root;  // the project's folder
    std::string kept;                                    // KeptStore's folder
    // Moves a full path to the system's trash, for plans that ask for it; a refusal rolls the whole step back. Without it such a plan is refused.
    std::function<bool(const std::string& full, std::string& error)> trash;
    // Told and asked between two files, from several threads: how far a stage is, and whether a person cancelled. A cancel takes everything back.
    std::function<void(std::string_view stage, std::size_t done, std::size_t of)> progress;
    std::function<bool()> cancelled;
    std::function<std::string()> refusal;  // asked first by every run, undo and redo; a reason such as play mode refuses it
};

struct FileResult {
    bool ok = false;
    std::vector<FileProblem> problems;  // why nothing was done, or what a roll back could not restore
    std::vector<std::string> left;      // files and values that kept somebody's later edit
    [[nodiscard]] bool changed_since() const noexcept;  // the problems are later edits only: asking for an OnChange helps
    [[nodiscard]] bool about_files() const noexcept;    // some file is in the way: leaving the step's files alone helps
    [[nodiscard]] std::string text() const;             // a line per problem, ten at most
};

class FileTransaction {
public:
    // Every reason the plan would not go through, against itself and the disk. Changes nothing.
    [[nodiscard]] static std::vector<FileProblem> check(const FileTransactionHost& host, const FilePlan& plan);
    // One step at a time per project, over all processes. Checks, keeps what is replaced, writes the journal, runs the steps. Null after a refusal or a failure, which is rolled back.
    [[nodiscard]] static std::shared_ptr<FileTransaction> apply(const FileTransactionHost& host, FilePlan plan, FileResult& result);
    // A finished step from its entry, after its object or the editor has gone: undo and redo work as before, without its participants.
    [[nodiscard]] static std::shared_ptr<FileTransaction> open(const FileTransactionHost& host, std::string_view id, FileResult& result);
    ~FileTransaction();
    FileTransaction(const FileTransaction&) = delete;
    FileTransaction& operator=(const FileTransaction&) = delete;

    // All files are compared with what the step left before the first one changes; a failure in the middle puts everything back.
    struct WriteUpdate {
        std::string path, bytes;
        std::optional<core::ContentHash> read_as;
    };
    [[nodiscard]] FileResult undo(OnChange on_change = OnChange::Refuse);
    [[nodiscard]] FileResult redo(OnChange on_change = OnChange::Refuse);
    [[nodiscard]] bool has_write(std::string_view path) const noexcept;
    [[nodiscard]] FileResult update_writes(std::vector<WriteUpdate> writes);
    [[nodiscard]] bool applied() const noexcept;
    [[nodiscard]] const std::string& kept_id() const noexcept;
    // Takes the step after this one into it (manual 14, "In a session"): one step from the state before this one to the state after `newer`.
    // False changes nothing: `newer` must only set values of files this one set too, from the content this one left, and both must stand.
    [[nodiscard]] bool absorb(const FileTransaction& newer);

    // Steps a crash cut short, each rolled back to the state before it: call it when a project opens, before anything reads its files.
    // A step of a process that still runs is left alone.
    struct Recovered {
        std::string id, what;
        FileResult result;         // `problems`: what could not be restored, with its kept copy, which is never cleaned; `left`: what a later step wrote
        std::size_t restored = 0;  // how many files and folders went back; none when the step had not begun or was back already
        std::vector<std::pair<std::string, std::string>> moves;  // what the step had moved, from and to: what names files elsewhere goes back too
        std::vector<std::string> made;                           // the files that were there through the step alone
        core::json::Value note;                                  // FilePlan::note
        bool open = false;                                       // nothing is given up: the next recovery tries again
        bool unread = false;                                     // open, since its journal or a path of it cannot be reached now: give_up is the way out when that stays
    };
    [[nodiscard]] static std::vector<Recovered> recover(const FileTransactionHost& host);
    // The same before a new step, which does it too: whoever holds the project's lock runs, so every open step is over. Only one whose journal cannot be read now is open afterwards.
    [[nodiscard]] static std::vector<Recovered> settle(const FileTransactionHost& host);
    [[nodiscard]] static bool left_open(const FileTransactionHost& host);  // whether there is anything to settle
    [[nodiscard]] static std::string text(const Recovered& r);             // what a person is told

    // Ends an open step whose journal does not read again or whose files cannot be reached: nothing takes it back any more, all stays as it is.
    // Refused while both can be, since the step can go back. `files`: what the journal names, or the entry without it, each perhaps half done.
    struct GivenUp {
        bool ok = false;
        std::string id, what, error;
        std::vector<std::string> files;
        std::size_t unnamed = 0;  // kept copies whose files the journal alone names, as a save's
        bool journal = false;     // the journal was read: `files` is every file of the step
    };
    [[nodiscard]] static GivenUp give_up(const FileTransactionHost& host, std::string_view id);
    [[nodiscard]] static std::string text(const GivenUp& g);

    // New contents a killed step left beside their places, "<file>.tmp-<entry id>", whose entry another engine ended without them.
    // The look reads names only; the clearing holds the project's lock and leaves what an open step or a living process may still use.
    [[nodiscard]] static std::vector<std::string> leftovers(const FileTransactionHost& host, const std::function<bool()>& stopped);
    struct Cleared { std::size_t removed = 0, refused = 0; };
    [[nodiscard]] static Cleared clear_leftovers(const FileTransactionHost& host, const std::vector<std::string>& files, const std::function<bool()>& stopped);

    struct State;

private:
    friend class FileRun;
    explicit FileTransaction(std::unique_ptr<State> state);
    [[nodiscard]] FileResult turn(bool forward, OnChange on_change);
    [[nodiscard]] static std::vector<Recovered> locked(const FileTransactionHost& host, bool all);
    std::unique_ptr<State> state_;
};

// A run in three parts, so that the files of a large step change beside the frame: begin on the thread of the host and the participants,
// files on any thread, end on the first one again. Until end the project's lock is held; a run that is never ended is taken back at the next open.
class FileRun {
public:
    [[nodiscard]] static std::unique_ptr<FileRun> begin(const FileTransactionHost& host, FilePlan plan, FileResult& result);
    [[nodiscard]] static std::unique_ptr<FileRun> begin(std::shared_ptr<FileTransaction> files, bool forward, OnChange on_change, FileResult& result);
    ~FileRun();
    FileRun(const FileRun&) = delete;
    FileRun& operator=(const FileRun&) = delete;
    void watch(std::function<void(std::string_view stage, std::size_t done, std::size_t of)> progress, std::function<bool()> cancelled);
    void files();
    // the two halves of end, for a caller that keeps the flushes off its thread: the states on the first thread, then the journal on any
    void turn_states();
    void write_end();
    [[nodiscard]] std::shared_ptr<FileTransaction> end(FileResult& result);  // null when nothing was changed

private:
    FileRun(std::shared_ptr<FileTransaction> files, FilePlan plan, bool first, bool forward, OnChange on_change);
    std::shared_ptr<FileTransaction> files_;
    FilePlan plan_;
    FileResult result_;
    platform::FileLock lock_;
    bool first_, forward_, ran_ = false, turning_ = false, turned_ = false, writing_ = false, written_ = false;
    OnChange on_change_;
};

// The names folders list, by their form without letter case; each folder is read once, so one lives no longer than one plan's check.
class ListedNames {
public:
    // The entry of `full`'s folder that is its name in other letter case, `except` left out; empty when there is none.
    [[nodiscard]] std::string other_case(const std::string& full, std::string_view except = {});
    // `relative` below the folder `base` as the folders list it: a part found only in other letter case,
    // and a folder whose letters are listed composed another way, take the listed name.
    [[nodiscard]] std::string as_listed(const std::string& base, std::string_view relative);

private:
    std::map<std::string, std::multimap<std::string, std::string>> folders_;
};
// ListedNames::other_case for one question. A case-sensitive volume keeps both names.
[[nodiscard]] std::string name_in_other_case(const std::string& full, std::string_view except = {});
// The place exists or its folder lists the name in other case: the same answer on every volume.
[[nodiscard]] bool name_taken(const std::string& full);

// Tests: asked before each stage ("space", "keep a", "flush", "journal", "contents", "end" of a passing plan) and each change ("move a -> b"). Fail is an error there, Crash ends the run as a killed process would.
enum class FileFault : std::uint8_t { None, Fail, Crash };
void set_file_fault(std::function<FileFault(std::string_view at)> fault);

}  // namespace jage::editor
