#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "document_files.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/document.hpp"

// Versions that replace open documents: kept ones (project.recover from) and recovery copies (choice=keep); manual 14, "Unsaved work".
namespace jage::editor {

// What an attempt needs of the disk: it asks for it, its look does it on any thread, and the next attempt finds it there.
class DiskWork {
public:
    struct Read {
        scene::Document doc;
        bool ok = false, there = false;  // it loaded; the project has files of it
        std::vector<scene::Issue> issues;
        std::string error;
    };
    [[nodiscard]] const Read* read(const scene::Project& project, std::string_view name);  // a document of the project as its files hold it; null until then
    struct Whole { std::shared_ptr<const scene::Document> doc; std::string error; };
    [[nodiscard]] const Whole* whole(const std::string& folder);  // a kept or copied one, every object read
    // `work` once under this key; null until the look has done it.
    template <class T> [[nodiscard]] T* once(std::string_view key, std::function<void(T&)> work) {
        Slot& slot = slots_[std::string(key)];
        if (slot.done) return static_cast<T*>(slot.result.get());
        if (slot.result != nullptr) return nullptr;
        const auto result = std::make_shared<T>();
        slot.result = result;
        wanted_.push_back([result, work = std::move(work)] { work(*result); });
        return nullptr;
    }
    template <class T> [[nodiscard]] T* done(std::string_view key) const {
        const auto it = slots_.find(key);
        return it != slots_.end() && it->second.done ? static_cast<T*>(it->second.result.get()) : nullptr;
    }
    void forget(std::string_view key) { slots_.erase(std::string(key)); }
    void forget_documents() { std::erase_if(slots_, [](const auto& slot) { return slot.first.starts_with("document"); }); }  // read() and what goes with it
    [[nodiscard]] std::shared_ptr<const scene::Document> copy_of(const OpenDocument& d);  // one for all who need it as it is now
    [[nodiscard]] bool waits() const noexcept { return !wanted_.empty(); }
    void run();  // any thread

private:
    struct Slot { std::shared_ptr<void> result; bool done = false; };
    struct Copy { std::uint64_t marks = 0; std::shared_ptr<const scene::Document> doc; };
    std::map<std::string, Slot, std::less<>> slots_;
    std::map<std::string, Copy> copies_;
    std::vector<std::function<void()>> wanted_;
};

// A streamed world holds each object once: which of the `sought` ones lie in the files of its documents that are not `open`.
struct WorldLook {
    struct World {
        std::string name, folder;
        std::set<std::string> open;
        std::unordered_set<std::uint64_t> sought;
        std::map<std::uint64_t, std::string> found;
        std::string error;
        bool looked = false;
    };
    std::vector<World> worlds;
    DiskWork disk;
    std::int64_t step = 0;        // the versions that one opening replaces are kept with its number
    void look(core::Work& work);  // any thread, when the session answered Look
};

// Documents read again from their files, all or none.
struct Session::Reload {
    std::vector<std::string> names, tied;
    std::set<std::string, std::less<>> clean;  // of a window, as it was asked: one of them that is edited since stays
    std::vector<Reread> set;
    std::uint64_t marks = 0;  // of the open documents `set` was fitted to
    bool fits = false;
    std::int64_t step = 0;
};
struct Reloading : WorldLook { Session::Reload reload; };
inline constexpr const char* kReloadTitle = "Reading scenes again";

struct KeptOpening : WorldLook {
    std::vector<std::string> ids;
    bool overwrite = false;
    std::string files, files_what;  // the entry of a file step that goes back
    std::size_t read_again = 0;     // of the scenes it changed
    Session::Reload reload;
    struct Holds {
        KeptStore store;
        std::vector<std::string> ids;
        ~Holds() { for (const std::string& id : ids) store.release(id); }
    };
    std::unique_ptr<Holds> holds;  // the entries that open, which those of the versions they replace must not clean away
    std::vector<std::string> opened, stand_elsewhere, stay;  // the answer: documents, "<object> in <document>", objects the version does not know
};

struct Recovery : WorldLook {
    bool keep = false, overwrite = false;
    std::string kind;
    // what stands between two looks
    std::set<std::string> opened, over;                                 // documents, and the folders of the sessions that are done with
    struct Aside {  // a copy kept as a version of its own
        VersionToKeep version;
        std::string what, folder, why;
        bool failed = false;  // it was to open: `why`, or the object that hangs together with those documents
        std::string object;
        std::vector<std::string> with;
        Stables beside;  // what the other copies of its session have
        bool unknown = false;  // one of them does not load, so nobody knows what this one had deleted
        std::string damaged;   // why this one does not load, a newer one than the one read
        bool older_open = false;
        // the look's
        bool kept = false;
        std::string id, refused;
        explicit Aside(VersionToKeep v) : version(std::move(v)) {}
    };
    struct Tail { std::string folder; std::vector<std::string> opens; std::vector<Aside> aside; };
    std::unique_ptr<Tail> tail;  // the session whose copies are open, with what is left to do on the disk
    std::vector<std::string> trouble;
};

inline constexpr const char* kRecoveryTitle = "Recovering unsaved work";
using LookAttempt = std::function<Session::KeptAnswer(Session&, std::string& error)>;
using LookDone = std::function<void(Session&, bool ok, const std::string& error)>;
// Asks `attempt` again after each look it wants, which goes beside the frame in a window and, as `client`, for a client's call; `done` hears the end.
void with_looks(Session& s, const char* title, const std::shared_ptr<WorldLook>& look, bool client, const LookAttempt& attempt, const LookDone& done);

}  // namespace jage::editor
