#include "jage/player/annotate_draft.hpp"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::player::annotate {
namespace {
using core::json::Object;
using core::json::Value;
using Picture = std::shared_ptr<const std::vector<std::uint8_t>>;

constexpr std::string_view kFile = "draft.json";
constexpr std::int64_t kLookNs = std::int64_t{3} * 1'000'000'000;

struct State {
    Annotation annotation;
    bool had_clip = false;
    Picture picture;
    Value view;
    std::uint64_t settles = 0;  // the left draft it was made of: with this on the disk that one's folder goes
};

// The nearest folder at or above `path` that is there; a drive's root is its own parent.
std::string standing_folder(std::string path) {
    for (std::string up; !platform::is_directory(path) && !(up = platform::parent_path(path)).empty() && up != path;) path = std::move(up);
    return path;
}

// What keeps a new folder or file at `path` from a full disk, for a message.
std::string full_disk(const std::string& path) { return platform::detail::full_disk(platform::join(standing_folder(path), "new"), 0); }

// The state a folder holds whole; null with the reason for any other.
std::unique_ptr<DraftCopy::Left> read_left(const std::string& folder, std::string& why) {
    std::string text;
    Value v;
    core::json::ParseError at;
    if (!platform::read_text(platform::join(folder, kFile), text)) { why = "draft.json cannot be read"; return nullptr; }
    if (!core::json::parse(text, v, at)) { why = "draft.json is not whole"; return nullptr; }
    const Value *annotation = v.find("annotation"), *view = v.find("camera"), *picture = v.find("picture");
    if (annotation == nullptr || picture == nullptr || picture->type() != core::json::Type::String || picture->as_string().find_first_of("/\\") != std::string::npos) { why = "draft.json lacks the annotation or its picture"; return nullptr; }
    auto left = std::make_unique<DraftCopy::Left>();
    Annotation& a = left->draft.info;
    if (!from_json(*annotation, a, why)) return nullptr;
    std::vector<std::uint8_t> bytes;
    assets::Image image;
    if (!platform::read_file(platform::join(folder, picture->as_string()), bytes)) { why = picture->as_string() + " cannot be read"; return nullptr; }
    if (!assets::decode_image_rgba8(bytes, image, why)) return nullptr;
    if (image.width != a.image.width || image.height != a.image.height) { why = picture->as_string() + " has another size than the annotation"; return nullptr; }
    left->draft.picture = std::make_shared<const std::vector<std::uint8_t>>(std::move(image.pixels));
    if (const Value* had = v.find("had_clip")) left->draft.lost_clip = had->as_bool();
    left->draft.category = a.category;
    left->draft.summary = a.summary;
    left->draft.marks.set_picture(a.image.width, a.image.height);
    left->draft.marks.load(std::exchange(a.strokes, {}), std::exchange(a.pins, {}));
    a.id.clear();
    a.summary.clear();
    if (view != nullptr) left->view = *view;
    return left;
}
}  // namespace

std::uint64_t desk_key(const DraftDesk& desk) {
    const Draft& d = desk.draft;
    std::uint64_t h = core::fnv1a64(d.summary);
    for (const std::uint64_t v : {core::fnv1a64(d.category), d.marks.revision(), desk.revision, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(d.picture.get())), static_cast<std::uint64_t>(d.empty() ? 1 : 2)})
        h = (h ^ v) * 0x100000001b3ULL;
    return h;
}

struct DraftCopy::Store {
    Store(std::string in, Clock clock) : root(std::move(in)), wall_ns(clock) {}
    const std::string root;
    const Clock wall_ns;

    std::mutex due_mutex;  // what is asked for
    std::optional<State> due;
    bool drop_due = false, look_due = false, check_due = false, queued = false;
    bool working = false;  // `work` writes a state or reads a left draft now
    std::uint64_t drop_settles = 0, taken = 0;  // the left draft take_left gave away
    std::unique_ptr<Left> found;

    std::mutex disk_mutex;  // the folders and everything below them
    std::string folder, picture_file;
    platform::FileLock lock;
    std::string home;  // the drive `folder` was made on
    Picture written;
    std::uint32_t pictures = 0;
    std::optional<State> last;  // the newest state, until its draft is dropped
    bool stood = false;         // it was written whole
    std::string why;            // else the file and the reason
    std::string left_folder;    // an ended program's, untouched until its draft is safe in `folder`
    std::uint64_t left = 0;     // counts them
    platform::FileLock left_lock;
    std::set<std::string> refused;
    bool told = false;

    // With its drive off, `root` may be a path on the disk below: nothing is made there. A drive put in over `home` leaves that one above `root`.
    [[nodiscard]] bool drive_there() const {
        if (home.empty()) return true;
        std::string at = standing_folder(root), now;
        if (platform::volume_of(at, now) && now.empty()) return true;
        while (now != home) {
            std::string up(platform::parent_path(at));
            if (up.empty() || up == at || !platform::volume_of(up, now)) return false;
            at = std::move(up);
        }
        return true;
    }
    void note_drive() {
        if (std::string now; platform::volume_of(root, now)) home = std::move(now);
    }

    // The folder of this copy, made again when it vanished.
    bool own_folder() {
        if (!folder.empty() && platform::exists(platform::join(folder, "lock"))) return true;
        if (!drive_there()) { why = "the drive with " + root + " is not there"; return false; }
        if (!folder.empty()) {
            const std::string held = platform::join(folder, "lock");
            lock.release();
            written.reset();
            if (platform::create_directories(folder) && lock.acquire(held)) { note_drive(); return true; }
            folder.clear();
            picture_file.clear();
        }
        const std::string name = platform::join(root, std::to_string((wall_ns != nullptr ? wall_ns() : platform::wall_ns()) / 1'000'000) + "-" + std::to_string(platform::current_process_id()));
        for (int i = 0; i < 64; ++i) {
            const std::string own = i == 0 ? name : name + "-" + std::to_string(i), held = platform::join(own, "lock");
            if (!platform::create_directories(own)) { why = "cannot make the folder " + own + full_disk(own); return false; }
            bool busy = false;
            if (!lock.acquire(held, &busy)) {
                why = "cannot write " + held + full_disk(held);
                // a folder without a draft may go under another program's look before its lock is held
                if (busy || !platform::exists(own)) continue;
                (void)platform::remove_empty_directory(own);
                return false;
            }
            if (platform::exists(platform::join(own, kFile))) { lock.release(); continue; }  // the draft of a copy that ended in this millisecond
            folder = platform::resolved_path(own);  // the spelling write_file_below takes
            if (folder.empty()) folder = own;
            note_drive();
            return true;
        }
        why = "every name for the folder " + name + " is taken";
        return false;
    }

    [[nodiscard]] bool stands() const {
        return stood && platform::exists(platform::join(folder, "lock")) && platform::exists(platform::join(folder, kFile)) && platform::exists(platform::join(folder, picture_file));
    }

    bool write(const State& s) {
        if (!own_folder()) return false;
        const std::string before = picture_file;
        if (written != s.picture || !platform::exists(platform::join(folder, picture_file))) {
            assets::Image image;
            image.width = s.annotation.image.width;
            image.height = s.annotation.image.height;
            image.format = assets::PixelFormat::RGBA8;
            image.pixels = *s.picture;
            const std::string next = "picture-" + std::to_string(++pictures) + ".png";
            if (!platform::write_file_below(folder, next, assets::encode_png(image), why)) return false;
            picture_file = next;
            written = s.picture;
        }
        Object o;
        if (s.had_clip) o.emplace_back("had_clip", Value(true));
        o.emplace_back("annotation", to_json(s.annotation));
        o.emplace_back("camera", s.view);
        o.emplace_back("picture", Value(picture_file));
        const std::string text = core::json::write(Value(std::move(o)));
        if (!platform::write_file_below(folder, kFile, {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}, why)) return false;
        if (!before.empty() && before != picture_file) (void)platform::remove_file(platform::join(folder, before));
        return true;
    }

    // The newest state is on the disk after it, or `why` says what is in the way.
    void keep() {
        if (!last.has_value() || stands()) return;
        stood = write(*last);
        if (stood) {
            told = false;
            settle(std::exchange(last->settles, 0));
        } else if (!std::exchange(told, true)) {
            core::emit(core::Severity::Warning, "annotate", "the annotation's draft has no copy on the disk, and it is tried again: " + why);
        }
    }

    void drop() {
        last.reset();
        told = false;
        if (folder.empty()) return;
        (void)platform::remove_file(platform::join(folder, kFile));
        if (!picture_file.empty()) (void)platform::remove_file(platform::join(folder, picture_file));
        picture_file.clear();
        written.reset();
    }

    void settle(std::uint64_t of) {
        if (of == 0 || of != left || left_folder.empty()) return;
        left_lock.release();
        (void)platform::remove_directory(std::exchange(left_folder, {}));
        const std::lock_guard asked(due_mutex);
        taken = 0;
    }

    // The newest draft of a program that ended. Its folder is held and stays as it is.
    std::unique_ptr<Left> find_left() {
        std::vector<platform::FileInfo> entries;
        if (!left_folder.empty() || !platform::list_directory(root, entries)) return nullptr;
        std::sort(entries.begin(), entries.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name > b.name; });
        for (const platform::FileInfo& e : entries) {
            const std::string at = platform::join(root, e.name);
            if (!e.directory || e.link || (!folder.empty() && e.name == platform::file_name(folder)) || e.name.find_first_not_of("0123456789-") != std::string::npos) continue;
            if (!left_lock.acquire(platform::join(at, "lock"))) continue;  // its program runs
            std::string unread;
            if (std::unique_ptr<Left> read = read_left(at, unread)) {
                left_folder = at;
                read->number = ++left;
                return read;
            }
            const bool nothing = !platform::exists(platform::join(at, kFile));
            left_lock.release();
            if (nothing) (void)platform::remove_directory(at);
            else if (refused.insert(at).second) core::emit(core::Severity::Warning, "annotate", "an annotation's draft was not read and stays in " + at + ": " + unread);
        }
        return nullptr;
    }

    // Until nothing is asked for any more.
    void work() {
        for (;;) {
            const std::lock_guard disk(disk_mutex);
            std::optional<State> state;
            std::uint64_t settles = 0;
            bool dropping = false, looking = false;
            {
                const std::lock_guard asked(due_mutex);
                state = std::exchange(due, std::nullopt);
                dropping = std::exchange(drop_due, false);
                settles = std::exchange(drop_settles, 0);
                looking = std::exchange(look_due, false);
                working = state.has_value() || looking;
                if (!state.has_value() && !dropping && !looking && !std::exchange(check_due, false)) { queued = false; return; }
            }
            if (dropping) {
                drop();
                settle(settles);
            }
            if (state.has_value()) {
                last = std::move(state);
                stood = false;
            }
            keep();
            if (looking) {
                std::unique_ptr<Left> read = find_left();
                const std::lock_guard asked(due_mutex);
                if (read != nullptr) found = std::move(read);
            }
        }
    }

    // On the caller's thread; empty with the newest state on the disk.
    std::string finish() {
        std::optional<core::LoadWait> held;
        {
            const std::lock_guard asked(due_mutex);
            check_due = true;
            if (working || look_due || due.has_value()) held.emplace("the draft of an annotation, before its project goes");
        }
        work();
        const std::lock_guard disk(disk_mutex);
        return last.has_value() && !stood ? why : std::string();
    }

    void end() {
        const std::string missing = finish();
        const std::lock_guard disk(disk_mutex);
        const bool older = !folder.empty() && platform::exists(platform::join(folder, kFile)), restored = last.has_value() && last->settles != 0 && last->settles == left;
        if (!missing.empty()) core::emit(core::Severity::Error, "annotate", std::string(older || restored ? "the last changes of the annotation's draft are lost: " : "the annotation's draft is lost: ") + missing);
        left_lock.release();
        lock.release();
        if (!folder.empty() && !older) (void)platform::remove_directory(folder);
        folder.clear();
        last.reset();
    }
};

DraftCopy::DraftCopy(std::string root, Clock wall_ns) : store_(std::make_shared<Store>(std::move(root), wall_ns)) {}
DraftCopy::~DraftCopy() { store_->end(); }

namespace {
template <typename Store>
void queue(const std::shared_ptr<Store>& store) {
    {
        const std::lock_guard asked(store->due_mutex);
        if (std::exchange(store->queued, true)) return;
    }
    if (!jobs::started()) { store->work(); return; }
    jobs::JobDesc job;
    job.name = "player.annotate-draft";
    job.subsystem = "player";
    job.background = true;
    job.fn = [store] { store->work(); };
    jobs::run(std::move(job));
}
}  // namespace

void DraftCopy::follow(const DraftDesk& desk, const std::function<Value()>& view) {
    const Draft& d = desk.draft;
    if (d.marks.dragging() || (!d.empty() && d.picture == nullptr)) return;
    const std::uint64_t key = desk_key(desk);
    const std::int64_t now = platform::monotonic_ns();
    if (std::exchange(followed_, key) == key) {
        if (d.empty() || now - looked_ns_ < kLookNs) return;
        looked_ns_ = now;
        {
            const std::lock_guard asked(store_->due_mutex);
            store_->check_due = true;
        }
        queue(store_);
        return;
    }
    looked_ns_ = now;
    if (d.empty()) {
        {
            const std::lock_guard asked(store_->due_mutex);
            store_->due.reset();
            store_->drop_due = true;
            store_->drop_settles = store_->taken;
        }
        queue(store_);
        return;
    }
    State s;
    s.had_clip = d.clip || d.lost_clip;
    s.annotation = d.info;
    s.annotation.category = d.category;
    s.annotation.summary = d.summary;
    s.annotation.strokes = d.marks.strokes();
    s.annotation.pins = d.marks.pins();
    s.annotation.id = derive_annotation_id(s.annotation);
    s.picture = d.picture;
    if (view) s.view = view();
    {
        const std::lock_guard asked(store_->due_mutex);
        s.settles = store_->taken;
        store_->due = std::move(s);
        store_->drop_due = false;
        store_->drop_settles = 0;
    }
    queue(store_);
}

void DraftCopy::look() {
    {
        const std::lock_guard asked(store_->due_mutex);
        store_->look_due = true;
    }
    queue(store_);
}

std::unique_ptr<DraftCopy::Left> DraftCopy::take_left() {
    const std::lock_guard asked(store_->due_mutex);
    if (store_->found != nullptr) store_->taken = store_->found->number;
    return std::move(store_->found);
}

std::function<std::string()> DraftCopy::keeper(std::uint64_t& state) const {
    state = followed_;
    return [store = store_] { return store->finish(); };
}

}  // namespace jage::player::annotate
