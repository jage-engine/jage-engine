// Photos and recordings (manual 26, "Photos and recordings"): the requests, the events, the photo's PNG job and the script ABI.
#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>
#if defined(__ANDROID__)
#include <android/api-level.h>
#endif

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/player/capture.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::player::capture {
namespace {

struct Service {
    std::mutex mutex;
    std::deque<PhotoRequest> photos;
    bool start_pending = false, stop_pending = false;
    RecordingDesc start;
    std::deque<Event> events;
    EncoderFactory factory;
    std::recursive_mutex recorder_mutex;
    Recorder recorder;
    jobs::Counter photos_written;
};

Service& service() {
    static Service* s = new Service();  // outlives every host and job of the process
    return *s;
}

bool absolute(std::string_view p) noexcept { return platform::is_absolute(p) || platform::is_absolute(p, platform::PathForm::Windows); }

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool has_parent_segment(std::string_view name) noexcept {
    for (std::size_t at = 0; at <= name.size();) {
        const std::size_t end = std::min(name.find_first_of("/\\", at), name.size());
        if (name.substr(at, end - at) == "..") return true;
        at = end + 1;
    }
    return false;
}

}  // namespace

#if !defined(__ANDROID__) && !defined(JAGE_PLAYER_MACOS_ENCODER)
std::unique_ptr<Encoder> create_platform_encoder() { return nullptr; }
#endif

std::string resolve(std::string_view name) {
    if (name.empty()) return {};
    for (const char c : name) if (static_cast<unsigned char>(c) < 0x20) return {};
    if (has_parent_segment(name)) return {};
    return absolute(name) ? platform::normalize(name) : platform::normalize(platform::join(platform::shared_data_path(), name));
}

Status validate_record_path(std::string_view given, std::string_view option, bool check_filesystem, std::string& resolved_out, std::string& error) {
    resolved_out.clear();
    error.clear();
    const std::string label = option.empty() ? std::string("recording") : std::string(option);
    if (given.empty()) {
        error = label + ": path is empty";
        return Status::BadRequest;
    }
    const std::string prefix = label + " " + std::string(given);
    for (const char c : given) {
        if (static_cast<unsigned char>(c) < 0x20) {
            error = prefix + ": path contains a control character";
            return Status::BadRequest;
        }
    }
    if (has_parent_segment(given)) {
        error = prefix + ": '..' is not allowed in a recording path; write a relative path without '..' (saved in the game's shared data folder) or an absolute path without '..'";
        return Status::BadRequest;
    }
    if (given.back() == '/' || given.back() == '\\') {
        error = prefix + ": path names a folder, not a file";
        return Status::BadRequest;
    }
    std::string candidate(given);
    const std::string ext = lower_ascii(platform::extension(candidate));
    if (ext.empty()) {
        if (!option.empty()) {
            error = prefix + ": recording path needs the .mp4 file ending";
            return Status::BadRequest;
        }
        candidate += ".mp4";
    } else if (ext != ".mp4") {
        error = prefix + ": unsupported file ending " + ext + " (only .mp4 has an encoder on this platform)";
        return Status::BadRequest;
    }
    if (!has_encoder()) {
        error = label + ": " + std::string(no_encoder_message()) + " (" + std::string(given) + ")";
        return Status::NoEncoder;
    }
    const std::string resolved = resolve(candidate);
    if (resolved.empty()) {
        error = prefix + ": path is not allowed";
        return Status::BadRequest;
    }
    if (check_filesystem) {
        if (platform::is_directory(resolved)) {
            error = prefix + ": path is a folder, not a file";
            return Status::FileError;
        }
        if (const std::string_view parent = platform::parent_path(resolved); !parent.empty()) {
            if (platform::exists(parent)) {
                if (!platform::is_directory(parent)) {
                    error = prefix + ": folder " + std::string(parent) + " cannot be created because a file exists at that path";
                    return Status::FileError;
                }
            } else if (!platform::create_directories(parent)) {
                error = prefix + ": folder " + std::string(parent) + " cannot be created";
                return Status::FileError;
            }
        }
        if (platform::exists(resolved)) {
            if (!platform::writable(resolved)) {
                error = prefix + ": file is not writable";
                return Status::FileError;
            }
        } else {
            bool existed = false;
            if (!platform::create_exclusive(resolved, {}, &existed, false)) {
                if (!existed || !platform::writable(resolved)) {
                    error = prefix + ": file cannot be written";
                    return Status::FileError;
                }
            } else {
                (void)platform::remove_file(resolved);
            }
        }
    }
    resolved_out = resolved;
    return Status::Ok;
}

void set_encoder_factory(EncoderFactory factory) {
    Service& s = service();
    std::lock_guard lock(s.mutex);
    s.factory = std::move(factory);
}

std::string_view no_encoder_message() noexcept {
#if defined(__ANDROID__)
    return no_encoder_message_for(true, android_get_device_api_level());
#elif defined(JAGE_PLAYER_MACOS_ENCODER)
    return {};
#else
    return no_encoder_message_for(false, 0);
#endif
}

bool has_encoder() {
    Service& s = service();
    {
        std::lock_guard lock(s.mutex);
        if (s.factory) return true;
    }
#if defined(__ANDROID__)
    return no_encoder_message_for(true, android_get_device_api_level()).empty();
#elif defined(JAGE_PLAYER_MACOS_ENCODER)
    return true;
#else
    return false;
#endif
}

Status request_photo(std::string_view name, bool hud) {
    const std::string path = resolve(name);
    if (path.empty()) return Status::BadRequest;
    Service& s = service();
    std::lock_guard lock(s.mutex);
    if (s.photos.size() >= 8) return Status::Busy;
    s.photos.push_back({path, hud});
    return Status::Ok;
}

Status start_recording(const RecordingDesc& desc, std::string* error) {
    std::string why;
    if (!valid(desc, why)) {
        if (error != nullptr) *error = std::move(why);
        return Status::BadRequest;
    }
    std::string resolved;
    if (const Status st = validate_record_path(desc.name, "", true, resolved, why); st != Status::Ok) {
        if (error != nullptr) *error = std::move(why);
        return st;
    }
    if (recording()) {
        if (error != nullptr) *error = "a recording is already running";
        return Status::Busy;
    }
    Service& s = service();
    std::lock_guard lock(s.mutex);
    s.start = desc;
    if (platform::extension(s.start.name).empty()) s.start.name += ".mp4";
    s.start_pending = true;
    s.stop_pending = false;
    return Status::Ok;
}

Status stop_recording() {
    Service& s = service();
    {
        std::lock_guard lock(s.mutex);
        if (s.start_pending) {
            s.start_pending = false;
            return Status::Ok;
        }
    }
    if (recording_state() == State::Idle) return Status::Idle;
    std::lock_guard lock(s.mutex);
    s.stop_pending = true;
    return Status::Ok;
}

bool recording() noexcept {
    Service& s = service();
    {
        std::lock_guard lock(s.mutex);
        if (s.start_pending) return true;
    }
    return recording_state() != State::Idle;
}

State recording_state() noexcept {
    RecorderLock l;
    return l.recorder.state();
}

RecorderStats recording_stats() noexcept {
    RecorderLock l;
    return l.recorder.stats();
}

RecordingDesc recording_desc() noexcept {
    RecorderLock l;
    return l.recorder.taken();
}

bool take_event(Event& out) {
    Service& s = service();
    std::lock_guard lock(s.mutex);
    if (s.events.empty()) return false;
    out = std::move(s.events.front());
    s.events.pop_front();
    return true;
}

void post_event(Event e) {
    Service& s = service();
    std::lock_guard lock(s.mutex);
    if (s.events.size() >= 64) s.events.pop_front();  // a game that never takes them keeps the newest
    s.events.push_back(std::move(e));
}

bool photo_requested() {
    Service& s = service();
    std::lock_guard lock(s.mutex);
    return !s.photos.empty();
}

bool take_photo(PhotoRequest& out) {
    Service& s = service();
    std::lock_guard lock(s.mutex);
    if (s.photos.empty()) return false;
    out = std::move(s.photos.front());
    s.photos.pop_front();
    return true;
}

void write_photo(const PhotoRequest& request, std::vector<std::uint8_t> rgba, std::uint32_t width, std::uint32_t height) {
    assets::Image img;
    img.width = width;
    img.height = height;
    img.format = assets::PixelFormat::RGBA8;
    img.pixels = std::move(rgba);
    jobs::JobDesc job;
    job.name = "player.photo";
    job.subsystem = "player";
    job.signal = &service().photos_written;
    job.top_level = true;
    job.fn = [img = std::move(img), path = request.path] {
        const std::string_view parent = platform::parent_path(path);
        if (!parent.empty()) (void)platform::create_directories(parent);
        if (img.pixels.size() != static_cast<std::size_t>(img.width) * img.height * 4 || !platform::write_file(path, assets::encode_png(img))) {
            core::emit(core::Severity::Error, "player", "the photo did not write to " + path);
            post_event({EventKind::PhotoFailed, path, "the file did not write"});
            return;
        }
        core::emit(core::Severity::Info, "player", "photo " + std::to_string(img.width) + "x" + std::to_string(img.height) + " written to " + path);
        post_event({EventKind::PhotoWritten, path, {}});
    };
    if (jobs::started()) {
        jobs::run(std::move(job));
    } else {
        job.fn();
    }
}

void wait_photos() {
    if (jobs::started()) jobs::wait(service().photos_written);
}

bool take_start(RecordingDesc& out) {
    Service& s = service();
    std::lock_guard lock(s.mutex);
    if (!s.start_pending) return false;
    s.start_pending = false;
    out = s.start;
    return true;
}

bool take_stop() {
    Service& s = service();
    std::lock_guard lock(s.mutex);
    const bool stop = s.stop_pending;
    s.stop_pending = false;
    return stop;
}

std::unique_ptr<Encoder> make_encoder() {
    Service& s = service();
    EncoderFactory f;
    {
        std::lock_guard lock(s.mutex);
        f = s.factory;
    }
    return f ? f() : create_platform_encoder();
}

RecorderLock::RecorderLock() : recorder(service().recorder) { service().recorder_mutex.lock(); }
RecorderLock::~RecorderLock() { service().recorder_mutex.unlock(); }

namespace {

std::uint32_t copy_out(const std::string& text, char* out, std::uint32_t capacity) {
    if (out != nullptr && capacity >= text.size()) std::memcpy(out, text.data(), text.size());
    return static_cast<std::uint32_t>(text.size());
}

std::int32_t capture_photo(const char* name, std::uint32_t length, std::uint32_t flags) {
    if (name == nullptr || length == 0) return static_cast<std::int32_t>(Status::BadRequest);
    return static_cast<std::int32_t>(request_photo(std::string_view(name, length), (flags & 1u) != 0));
}

std::int32_t record_with(const char* name, std::uint32_t length, const std::uint32_t* params, std::uint32_t flags, bool with_rate) {
    if (name == nullptr || length == 0) return static_cast<std::int32_t>(Status::BadRequest);
    RecordingDesc d;
    d.name = std::string(name, length);
    if (params != nullptr) {
        d.width = params[0];
        d.height = params[1];
        d.fps = params[2];
        d.bitrate = params[3];
        if (with_rate) d.fps_den = params[4];
    }
    d.audio = (flags & 1u) != 0;
    d.hud = (flags & 2u) != 0;
    return static_cast<std::int32_t>(start_recording(d));
}

std::int32_t capture_stop() { return static_cast<std::int32_t>(stop_recording()); }

std::int32_t capture_record(const char* name, std::uint32_t length, const std::uint32_t* params, std::uint32_t flags) { return record_with(name, length, params, flags, false); }
std::int32_t capture_record_rate(const char* name, std::uint32_t length, const std::uint32_t* params, std::uint32_t flags) { return record_with(name, length, params, flags, true); }

std::uint32_t state_with(std::uint32_t* out, bool with_rate) {
    RecordingDesc d;
    RecorderStats st;
    State state = State::Idle;
    {
        RecorderLock l;
        d = l.recorder.taken();
        st = l.recorder.stats();
        state = l.recorder.state();
    }
    if (out != nullptr) {
        const std::uint32_t v[7] = {d.width, d.height, d.fps, static_cast<std::uint32_t>(st.frames), static_cast<std::uint32_t>(st.missed), static_cast<std::uint32_t>(st.paused_ns / 1'000'000), d.fps_den};
        std::memcpy(out, v, (with_rate ? 7 : 6) * sizeof(std::uint32_t));
    }
    if (state == State::Idle && recording()) return 3;
    return static_cast<std::uint32_t>(state);
}

std::uint32_t capture_state(std::uint32_t* out) { return state_with(out, false); }
std::uint32_t capture_state_rate(std::uint32_t* out) { return state_with(out, true); }

std::uint32_t capture_event(std::uint32_t* kind, char* out, std::uint32_t capacity) {
    Service& s = service();
    std::lock_guard lock(s.mutex);
    if (s.events.empty()) return 0;
    const Event& e = s.events.front();
    const std::string text = e.detail.empty() ? e.path : e.path + "\n" + e.detail;
    if (out == nullptr || capacity < text.size()) return static_cast<std::uint32_t>(text.size());
    if (kind != nullptr) *kind = static_cast<std::uint32_t>(e.kind);
    const std::uint32_t n = copy_out(text, out, capacity);
    s.events.pop_front();
    return n;
}

void fill(JageApi& t) {
    t.capture_photo = &capture_photo;
    t.capture_record = &capture_record;
    t.capture_stop = &capture_stop;
    t.capture_state = &capture_state;
    t.capture_event = &capture_event;
    t.capture_record_rate = &capture_record_rate;
    t.capture_state_rate = &capture_state_rate;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::player::capture
