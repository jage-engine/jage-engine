// The gallery and share sheet consumer, its checks and the null backend (manual 04, "Gallery and share sheet").
#include <atomic>
#include <cctype>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "share_internal.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"

namespace jage::platform::share {
namespace {

std::string lower_extension(std::string_view path) {
    const std::size_t slash = path.find_last_of("/\\");
    const std::string_view leaf = slash == std::string_view::npos ? path : path.substr(slash + 1);
    const std::size_t dot = leaf.rfind('.');
    std::string out;
    if (dot == std::string_view::npos || dot == 0) return out;
    for (const char c : leaf.substr(dot + 1)) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

std::string_view leaf_of(std::string_view path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

Status resolve(std::string_view in, std::string& out, std::string& error) {
    if (in.empty()) { error = "the path is empty"; return Status::InvalidRequest; }
    if (in.find('\0') != std::string_view::npos) { error = "the path holds a NUL byte"; return Status::InvalidRequest; }
    if (is_absolute(in)) {
        out = std::string(in);
    } else {
        std::string folded;
        if (!fold_relative(in, folded, error)) return Status::InvalidRequest;
        out = join(shared_data_path(), folded);
    }
    FileInfo info;
    if (!stat(out, info) || info.directory) { error = "no file at " + out; return Status::NoFile; }
    return Status::Ok;
}

// The null backend: outcomes by its configuration, at once or when complete() names one.
class NullBackend final : public SystemBackend {
public:
    std::string_view name() const noexcept override { return "null"; }
    void capabilities(bool& gallery, bool& sheet, std::string& reason) override {
        const std::lock_guard lock(mutex_);
        gallery = config_.gallery;
        sheet = config_.sheet;
        reason = config_.reason;
    }
    bool albums(std::string& reason) override {
        const std::lock_guard lock(mutex_);
        reason = config_.album ? std::string() : config_.reason;
        return config_.album;
    }
    void save(const SaveRequest& r) override {
        Outcome o;
        std::string detail, skipped;
        {
            const std::lock_guard lock(mutex_);
            ++received_.saves;
            received_.path = r.path;
            received_.name = r.name;
            received_.mime = r.mime;
            received_.media = r.media;
            received_.album = r.album;
            if (config_.hold) { held_ = r.id; return; }
            o = config_.save;
            detail = !config_.detail.empty() ? config_.detail : o == Outcome::Saved ? "null:" + std::to_string(r.id) : std::string();
            if (o == Outcome::Saved && !r.album.empty()) skipped = config_.album_skip;
        }
        report(r.id, o, std::move(detail), std::move(skipped));
    }
    void open(const SheetRequest& r) override {
        Outcome o;
        std::string detail;
        {
            const std::lock_guard lock(mutex_);
            ++received_.sheets;
            received_.subject = r.subject;
            received_.text = r.text;
            received_.files = r.paths;
            received_.mimes = r.mimes;
            if (config_.hold) { held_ = r.id; return; }
            o = config_.share;
            detail = !config_.detail.empty() ? config_.detail : o == Outcome::Shared ? "null" : std::string();
        }
        report(r.id, o, std::move(detail));
    }
    void configure(const null_backend::Config& c) {
        const std::lock_guard lock(mutex_);
        config_ = c;
        held_ = 0;
    }
    bool complete(Outcome o, std::string_view detail) {
        RequestId id = 0;
        {
            const std::lock_guard lock(mutex_);
            id = std::exchange(held_, 0);
        }
        if (id == 0) return false;
        report(id, o, std::string(detail));
        return true;
    }
    null_backend::Received received() {
        const std::lock_guard lock(mutex_);
        return received_;
    }

private:
    std::mutex mutex_;
    null_backend::Config config_;
    null_backend::Received received_;
    RequestId held_ = 0;
};

struct State {
    std::mutex mutex;
    std::atomic<SystemBackendFactory> factory{nullptr};
    Backend selected = Backend::System;
    std::unique_ptr<SystemBackend> system;
    bool system_made = false;
    NullBackend null;
    RequestId next = 1;
    RequestId open = 0;  // accepted, its event not yet polled
    bool reported = false;
    std::deque<Event> events;
};

State& state() {
    static State s;
    return s;
}

// The selected backend, made on its first use; null when the build has none. Under the lock.
SystemBackend* backend_locked(State& s) {
    if (s.selected == Backend::Null) return &s.null;
    if (!s.system_made) {
        s.system_made = true;
        const SystemBackendFactory f = s.factory.load();
        s.system = f != nullptr ? f() : detail::make_builtin_backend();
    }
    return s.system.get();
}

void end_open_locked(State& s, std::string reason) {
    if (s.open == 0 || s.reported) return;
    s.reported = true;
    s.events.push_back(Event{s.open, Outcome::Failed, std::move(reason)});
}

// Takes the slot for a new request: Busy while one is open, NotSupported without a backend.
Status begin(SystemBackend*& backend, RequestId& id) {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    if (s.open != 0) return Status::Busy;
    backend = backend_locked(s);
    if (backend == nullptr) return Status::NotSupported;
    id = s.next;
    s.open = id;
    s.reported = false;
    ++s.next;
    return Status::Ok;
}

}  // namespace

std::string_view status_name(Status s) noexcept {
    switch (s) {
    case Status::Ok: return "ok";
    case Status::NotSupported: return "not-supported";
    case Status::Busy: return "busy";
    case Status::InvalidRequest: return "invalid-request";
    case Status::NoFile: return "no-file";
    }
    return "unknown";
}

std::string_view outcome_name(Outcome o) noexcept {
    switch (o) {
    case Outcome::Saved: return "saved";
    case Outcome::Shared: return "shared";
    case Outcome::Dismissed: return "dismissed";
    case Outcome::Denied: return "denied";
    case Outcome::Failed: return "failed";
    }
    return "unknown";
}

std::string_view media_name(Media m) noexcept { return m == Media::Video ? "video" : "image"; }

std::string_view mime_type(std::string_view path) noexcept {
    struct Row { std::string_view ext, mime; };
    static constexpr Row kRows[] = {{"png", "image/png"}, {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"gif", "image/gif"}, {"webp", "image/webp"},
                                    {"mp4", "video/mp4"}, {"mov", "video/quicktime"}, {"txt", "text/plain"}, {"csv", "text/csv"}, {"json", "application/json"},
                                    {"pdf", "application/pdf"}, {"zip", "application/zip"}};
    const std::string ext = lower_extension(path);
    for (const Row& r : kRows)
        if (r.ext == ext) return r.mime;
    return "application/octet-stream";
}

Status check_item(const GalleryItem& item, std::string& path, std::string& name, Media& media, std::string& error) {
    const std::string ext = lower_extension(item.path);
    if (ext == "png" || ext == "jpg" || ext == "jpeg") media = Media::Image;
    else if (ext == "mp4" || ext == "mov") media = Media::Video;
    else { error = "the gallery takes PNG or JPEG images and MP4 or MOV videos, not " + std::string(leaf_of(item.path)); return Status::InvalidRequest; }
    name = item.name.empty() ? std::string(leaf_of(item.path)) : item.name;
    if (name.size() > kMaxNameBytes) { error = "the name is longer than " + std::to_string(kMaxNameBytes) + " bytes"; return Status::InvalidRequest; }
    for (const char c : name) {
        if (c == '/' || c == '\\' || static_cast<unsigned char>(c) < 0x20) { error = "the name " + name + " holds a folder separator or a control character"; return Status::InvalidRequest; }
    }
    if (name.empty() || name.front() == '.') { error = "the name " + name + " is empty or starts with a dot"; return Status::InvalidRequest; }
    if (lower_extension(name).empty()) name += "." + ext;
    else if (mime_type(name) != mime_type(item.path)) { error = "the name " + name + " has another file type than " + std::string(leaf_of(item.path)); return Status::InvalidRequest; }
    if (item.album.has_value()) {
        if (const Status s = check_album(*item.album, error); s != Status::Ok) return s;
    }
    return resolve(item.path, path, error);
}

Status check_album(std::string_view album, std::string& error) {
    const std::string quoted = "the album \"" + std::string(album) + "\"";
    if (album.empty()) { error = "the album is empty: name one or pass none"; return Status::InvalidRequest; }
    if (album.size() > kMaxAlbumBytes) { error = "the album is longer than " + std::to_string(kMaxAlbumBytes) + " bytes"; return Status::InvalidRequest; }
    for (const char c : album) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F || std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos) {
            error = quoted + " holds a folder separator, a control character or one of : * ? \" < > |";
            return Status::InvalidRequest;
        }
    }
    if (album.front() == '.' || album.front() == ' ' || album.back() == ' ' || album.back() == '.') {
        error = quoted + " starts with a dot or a space or ends with one";
        return Status::InvalidRequest;
    }
    return Status::Ok;
}

Status check_sheet(const Sheet& sheet, std::vector<std::string>& paths, std::string& error) {
    paths.clear();
    if (sheet.subject.size() > kMaxSubjectBytes) { error = "the subject is longer than " + std::to_string(kMaxSubjectBytes) + " bytes"; return Status::InvalidRequest; }
    if (sheet.text.size() > kMaxTextBytes) { error = "the text is longer than " + std::to_string(kMaxTextBytes) + " bytes"; return Status::InvalidRequest; }
    if (sheet.files.size() > kMaxFiles) { error = "the sheet takes at most " + std::to_string(kMaxFiles) + " files"; return Status::InvalidRequest; }
    if (sheet.text.empty() && sheet.files.empty()) { error = "the sheet has neither text nor a file"; return Status::InvalidRequest; }
    for (const std::string& f : sheet.files) {
        std::string full;
        if (const Status s = resolve(f, full, error); s != Status::Ok) return s;
        paths.push_back(std::move(full));
    }
    return Status::Ok;
}

void select(Backend b) {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    if (b == s.selected) return;
    end_open_locked(s, "the backend changed while the request was open");
    s.selected = b;
}

Backend selected() noexcept {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    return s.selected;
}

Availability availability() {
    Availability a;
    SystemBackend* b = nullptr;
    {
        State& s = state();
        const std::lock_guard lock(s.mutex);
        b = backend_locked(s);
    }
    if (b == nullptr) {
        a.backend = "none";
        a.reason = std::string(detail::builtin_missing_reason());
        return a;
    }
    a.backend = b->name();
    b->capabilities(a.gallery, a.sheet, a.reason);
    if (!a.gallery) a.album_reason = a.reason;
    else a.album = b->albums(a.album_reason);
    return a;
}

Status save_to_gallery(const GalleryItem& item, RequestId* id) {
    if (id != nullptr) *id = 0;
    SaveRequest r;
    std::string error;
    if (const Status s = check_item(item, r.path, r.name, r.media, error); s != Status::Ok) return s;
    r.mime = std::string(mime_type(r.path));
    r.album = item.album.value_or(std::string());
    SystemBackend* b = nullptr;
    if (const Status s = begin(b, r.id); s != Status::Ok) return s;
    bool gallery = false, sheet = false;
    std::string reason;
    b->capabilities(gallery, sheet, reason);
    if (gallery && item.album.has_value()) gallery = b->albums(reason);
    if (!gallery) {
        State& st = state();
        const std::lock_guard lock(st.mutex);
        st.open = 0;
        return Status::NotSupported;
    }
    if (id != nullptr) *id = r.id;
    b->save(r);
    return Status::Ok;
}

Status open_sheet(const Sheet& sheet, RequestId* id) {
    if (id != nullptr) *id = 0;
    SheetRequest r;
    std::string error;
    if (const Status s = check_sheet(sheet, r.paths, error); s != Status::Ok) return s;
    for (const std::string& p : r.paths) r.mimes.emplace_back(mime_type(p));
    r.subject = sheet.subject;
    r.text = sheet.text;
    SystemBackend* b = nullptr;
    if (const Status s = begin(b, r.id); s != Status::Ok) return s;
    bool gallery = false, can_share = false;
    std::string reason;
    b->capabilities(gallery, can_share, reason);
    if (!can_share) {
        State& st = state();
        const std::lock_guard lock(st.mutex);
        st.open = 0;
        return Status::NotSupported;
    }
    if (id != nullptr) *id = r.id;
    b->open(r);
    return Status::Ok;
}

bool busy() noexcept {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    return s.open != 0;
}

bool poll(Event& out) {
    State& s = state();
    SystemBackend* b = nullptr;
    {
        const std::lock_guard lock(s.mutex);
        if (s.open != 0 && !s.reported) b = backend_locked(s);
    }
    if (b != nullptr) b->pump();
    const std::lock_guard lock(s.mutex);
    if (s.events.empty()) return false;
    out = std::move(s.events.front());
    s.events.pop_front();
    if (out.id == s.open) s.open = 0;
    return true;
}

void shutdown() {
    std::unique_ptr<SystemBackend> gone;
    {
        State& s = state();
        const std::lock_guard lock(s.mutex);
        gone = std::move(s.system);
        s.system_made = false;
        s.open = 0;
        s.reported = false;
        s.events.clear();
    }
}

void register_system_backend(SystemBackendFactory factory) noexcept { state().factory.store(factory); }

void report(RequestId id, Outcome outcome, std::string detail) { report(id, outcome, std::move(detail), std::string()); }

void report(RequestId id, Outcome outcome, std::string detail, std::string album_skipped) {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    if (id == 0 || id != s.open || s.reported) return;
    s.reported = true;
    s.events.push_back(Event{id, outcome, std::move(detail), outcome == Outcome::Saved ? std::move(album_skipped) : std::string()});
}

}  // namespace jage::platform::share

namespace jage::platform::share::null_backend {

void configure(const Config& c) {
    {
        State& s = state();
        const std::lock_guard lock(s.mutex);
        if (s.selected == Backend::Null) end_open_locked(s, "the null backend was configured while the request was open");
    }
    state().null.configure(c);
}

bool complete(Outcome o, std::string_view detail) { return state().null.complete(o, detail); }

Received received() { return state().null.received(); }

}  // namespace jage::platform::share::null_backend
