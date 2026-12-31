#include "jage/platform/profile_recording.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <condition_variable>
#include <map>
#include <limits>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"

namespace jage::platform {
namespace {
using core::TraceKind;
using core::TracePacket;
constexpr std::string_view magic =
    "JAGEPRF1 LE origin:i64ns wall:i64ns\n"
    "kind:u8(Zone,Counter,Frame,Gap,Step,Heartbeat,Log,Gpu,Memory,End) start:i64ns end:i64ns thread:u32 depth:u32 "
    "frame:u64 worker:u32 id:u64 signal:u64 dependency:u64 value:i64 name:u8+utf8 area:u8+utf8\n";
constexpr std::int64_t day = 86'400'000'000'000LL;
constexpr std::size_t footer_space = 640;

// One recording owns the stream. Its writer drains packets even while the allocator is busy.
struct MemorySampler {
    struct Request {
        core::Nanoseconds stamp = 0;
        void (*sample)(core::Nanoseconds) = nullptr;
    };
    std::mutex mutex;
    std::condition_variable changed;
    using Batch = std::array<Request, static_cast<std::size_t>(MemorySample::Counters) + 1>;
    Batch requests{};
    bool open = false;
    std::atomic<bool> wanted{false};

    static void run(void* user) {
        auto& self = *static_cast<MemorySampler*>(user);
        set_current_thread_name("jage-profile-memory");
        for (;;) {
            Batch batch;
            {
                std::unique_lock lock(self.mutex);
                self.changed.wait(lock, [&] { return !self.open || self.wanted.load(); });
                if (!self.wanted.exchange(false)) return;
                batch = std::exchange(self.requests, Batch{});
            }
            for (const Request& r : batch) if (r.sample != nullptr) r.sample(r.stamp);
        }
    }
};

MemorySampler& memory_sampler() {
    static auto* sampler = new MemorySampler;
    return *sampler;
}

bool valid_token(std::string_view token) {
    return !token.empty() && token.size() <= 19 && token.find_first_not_of("0123456789") == std::string_view::npos;
}

std::string folder(std::string_view project) { return join(project, "cache/profiler"); }

template <class T>
void put(std::string& out, T value) {
    static_assert(std::endian::native == std::endian::little);
    out.append(reinterpret_cast<const char*>(&value), sizeof(T));
}

template <class T>
bool take(std::string_view& in, T& value) {
    if (in.size() < sizeof(T)) return false;
    std::memcpy(&value, in.data(), sizeof(T));
    in.remove_prefix(sizeof(T));
    return true;
}

void encode(std::string& out, const TracePacket& p) {
    put(out, p.kind);
    put(out, p.start);
    put(out, p.end);
    put(out, p.thread);
    put(out, p.depth);
    put(out, p.frame);
    put(out, p.worker);
    put(out, p.id);
    put(out, p.signal);
    put(out, p.dependency);
    put(out, p.value);
    const auto field = [&](const auto& text) {
        const auto n = static_cast<std::uint8_t>(std::find(text,text+sizeof(text)-1,0)-text);
        put(out, n);
        out.append(text, n);
    };
    field(p.name);
    field(p.area);
}

template <std::size_t N>
bool text_field(std::string_view& in, char (&s)[N]) {
    std::uint8_t n = 0;
    if (!take(in, n) || n >= N || in.size() < n) return false;
    std::memcpy(s, in.data(), n);
    s[n] = 0;
    in.remove_prefix(n);
    return true;
}

bool decode(std::string_view& in, TracePacket& p) {
    return take(in, p.kind) && p.kind <= TraceKind::End && take(in, p.start) && take(in, p.end) &&
           p.start >= 0 && p.end >= p.start && p.end <= day && take(in, p.thread) && take(in, p.depth) &&
           take(in, p.frame) && take(in, p.worker) && take(in, p.id) && take(in, p.signal) && take(in, p.dependency) &&
           take(in, p.value) && text_field(in, p.name) && text_field(in, p.area);
}

TracePacket gap(std::int64_t start, std::int64_t end, std::int64_t count, const char* message) {
    TracePacket p;
    p.kind = TraceKind::Gap;
    p.start = start;
    p.end = end;
    p.value = count;
    std::copy_n(message, std::min(sizeof(p.name) - 1, std::strlen(message)), p.name);
    return p;
}

bool load(std::string_view path, Recording& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!read_file_bounded(path, kRecordingLimit + (16ull << 20), bytes) || bytes.size() < magic.size() + 16) {
        error = "Cannot read profiler recording " + std::string(path);
        return false;
    }
    std::string_view in(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!in.starts_with(magic)) { error = "Unknown profiler recording format"; return false; }
    in.remove_prefix(magic.size());
    if (!take(in, out.origin) || !take(in, out.wall) || out.origin < 0) { error = "Invalid profiler clock"; return false; }
    std::int64_t last = 0;
    while (!in.empty()) {
        TracePacket p;
        if (!decode(in, p)) break;
        if (p.kind == TraceKind::End) {
            if (p.value <= 0 || p.value > static_cast<std::int64_t>(RecordingEnd::WriteError)) break;
            out.result = static_cast<RecordingEnd>(p.value);
            return true;
        }
        last = std::max(last, p.end);
        out.rows.push_back(p);
    }
    out.rows.push_back(gap(last, last, 1, "Recording interrupted"));
    return true;
}
}  // namespace

void Recording::index_window() {
    window.clear();
    first_picture = 0;
    std::int64_t last = -1;
    for (const auto& p : rows) {
        if ((p.thread & 0x80000000u) != 0) continue;
        if (p.kind == TraceKind::Gap && std::string_view(p.area) == "Window") last = -1;
        if (p.kind != TraceKind::Heartbeat) continue;
        if (p.value == 1 && !first_picture) first_picture = p.start;
        if (last >= 0 && p.start > last) {
            const bool stopped = p.value != 2 && p.start - last > 100'000'000;
            if (!stopped && !window.empty() && window.back().end == last && !window.back().stopped)
                window.back().end = p.start;
            else window.push_back({last, p.start, stopped});
        }
        last = p.start;
    }
}

std::int64_t Recording::stood_still(std::int64_t from, std::int64_t to) const noexcept {
    std::int64_t time = 0;
    for (const auto& w : window) {
        if (w.start >= to) break;
        if (w.stopped && w.end > from) time += std::min(w.end, to) - std::max(w.start, from);
    }
    return time;
}

ProfileComparison compare_recordings(const Recording& baseline, const Recording& current, std::int64_t allowed_ns) {
    ProfileComparison result;
    std::map<std::string,StepChange> steps;
    const auto collect = [&](const Recording& capture, bool before) {
        bool valid = capture.result == RecordingEnd::Complete;
        for (const auto& p : capture.rows) {
            if (p.kind == TraceKind::Gap) valid = false;
            if (p.kind != TraceKind::Step || (p.thread & 0x80000000u) != 0) continue;
            const std::string key = std::string(p.area) + "/" + p.name;
            auto& step = steps[key];
            step.name = key;
            auto& ns = before ? step.before : step.after;
            ns = std::max<std::int64_t>(ns,0);
            if (p.end - p.start > std::numeric_limits<std::int64_t>::max() - ns) valid = false;
            else ns += p.end - p.start;
        }
        return valid;
    };
    const bool a = collect(baseline,true);
    const bool b = collect(current,false);
    result.valid = a && b && allowed_ns >= 0;
    bool comparable = false;
    for (auto& pair : steps) {
        const auto& step = pair.second;
        if (step.before < 0 || step.after < 0) {
            if (!step.name.starts_with("Play start/")) result.valid = false;
        } else {
            comparable = true;
            if (step.after-step.before > allowed_ns) result.slower = true;
        }
        result.steps.push_back(step);
    }
    result.valid = result.valid && comparable;
    return result;
}

bool save_recording(std::string_view path, const Recording& data) {
    if (exists(std::string(path) + ".part")) return false;
    std::string bytes(magic);
    put(bytes, data.origin);
    put(bytes, data.wall);
    TracePacket footer;
    footer.kind = TraceKind::End;
    footer.value = static_cast<std::int64_t>(data.result);
    for (const auto& row : data.rows) {
        encode(bytes, row);
        footer.end = std::max(footer.end, row.end);
    }
    footer.start = footer.end;
    encode(bytes, footer);
    return bytes.size() <= kRecordingLimit + (16ull << 20) &&
           write_file(path, {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
}

bool read_recording(std::string_view path, Recording& out, std::string& error) {
    out = {};
    error.clear();
    if (!load(path, out, error)) return false;
    Recording child;
    std::string ignored;
    const auto sidecar = std::string(path) + ".part";
    if (exists(sidecar) && !is_link(sidecar)) {
        if (!load(sidecar, child, ignored)) out.rows.push_back(gap(0,0,1,"Child recording unavailable"));
        const auto shift = child.origin - out.origin;
        if (!child.rows.empty() && shift >= 0 && shift <= day) {
            for (auto& p : child.rows) {
                if (p.end > day - shift) continue;
                p.thread |= 0x80000000u;
                p.start += shift;
                p.end += shift;
                out.rows.push_back(p);
            }
        }
    }
    std::stable_sort(out.rows.begin(), out.rows.end(), [](const auto& a, const auto& b) { return a.start < b.start; });
    out.index_window();
    return true;
}

namespace {
struct CacheBudget {
    std::uint64_t remaining = kRecordingCacheBytes;
    unsigned starts = 0;
    constexpr bool keep(std::uint64_t bytes, bool play) {
        if (play && ++starts > 10) return false;
        if (bytes > remaining) { remaining = 0; return false; }
        remaining -= bytes;
        return true;
    }
};
static_assert([] {
    CacheBudget budget;
    return budget.keep(144ull << 20,true) && budget.keep(128ull << 20,false) && budget.keep(144ull << 20,true) &&
           !budget.keep(128ull << 20,true) && !budget.keep(1024,false);
}());
struct CachedRecording {
    std::string path, token;
    std::uint64_t bytes;
    bool play, child;
};
std::vector<CachedRecording> cache_entries(std::string_view project) {
    std::vector<FileInfo> files;
    const auto dir = folder(project);
    if (is_link(join(project,"cache")) || is_link(dir)) return {};
    (void)list_directory(dir,files);
    std::vector<CachedRecording> entries;
    const auto valid = [](const std::string& path, std::uint64_t& bytes) {
        MappedFile header;
        if (is_link(path) || !header.open(path) || header.bytes().size() < magic.size()+16 ||
            std::memcmp(header.bytes().data(),magic.data(),magic.size()) != 0) return false;
        bytes += header.bytes().size();
        return true;
    };
    for (const auto& f : files) {
        std::string_view name = f.name;
        const bool play = name.starts_with("play-");
        if (f.link || f.directory || (!play && !name.starts_with("capture-")) || !name.ends_with(".jprof")) continue;
        name.remove_prefix(play ? 5 : 8);
        name.remove_suffix(6);
        if (!valid_token(name) || name.size() != 19 || f.size > kRecordingLimit || f.size < magic.size()) continue;
        const auto path = join(dir,f.name);
        std::uint64_t bytes = 0;
        if (!valid(path,bytes)) continue;
        const bool child = valid(path+".part",bytes);
        entries.push_back({path,std::string(name),bytes,play,child});
    }
    std::sort(entries.begin(),entries.end(),[](const auto& a,const auto& b){ return a.token > b.token; });
    return entries;
}
}
std::vector<std::string> play_recordings(std::string_view project) {
    std::vector<std::string> paths;
    for (const auto& entry : cache_entries(project)) if (entry.play) paths.push_back(entry.path);
    return paths;
}

void request_memory_sample(MemorySample kind, core::Nanoseconds stamp, void (*sample)(core::Nanoseconds)) {
    auto& sampler = memory_sampler();
    {
        std::lock_guard lock(sampler.mutex);
        if (!sampler.open || !core::profile_stream_active() || static_cast<std::size_t>(kind) >= sampler.requests.size()) return;
        sampler.requests[static_cast<std::size_t>(kind)] = {stamp, sample};
        sampler.wanted = true;
    }
    sampler.changed.notify_one();
}

ProfileRecorder& play_recorder() {
    static ProfileRecorder* recorder = new ProfileRecorder(true);
    return *recorder;
}

ProfileRecorder::~ProfileRecorder() {
    finish(RecordingEnd::Interrupted);
    if (thread_.joinable) join_thread(thread_);
}

bool ProfileRecorder::start(std::string_view project, bool play, std::string_view child_token, std::uint64_t limit) {
    return start_with(project, play, child_token, limit, &start_thread_with_stack);
}

bool ProfileRecorder::start_with(std::string_view project, bool play, std::string_view child_token, std::uint64_t limit, decltype(&start_thread_with_stack) launch) {
    if (busy() || project.empty() || limit < 1280 || (!child_token.empty() && !valid_token(child_token))) return false;
    if (thread_.joinable) join_thread(thread_);
    if (!core::start_profile_stream()) return false;
    {
        auto& sampler = memory_sampler();
        std::lock_guard lock(sampler.mutex);
        sampler.open = true;
    }
    origin_ = monotonic_ns();
    offset_ = core::now();
    wall_ = wall_ns();
    const bool child = !child_token.empty();
    token_ = child ? std::string(child_token) : std::to_string(wall_);
    path_ = join(folder(project), (play ? "play-" : "capture-") + token_ + (child ? ".jprof.part" : ".jprof"));
    request_ = RecordingEnd::Running;
    result_ = RecordingEnd::Running;
    until_ = 0;
    lost_ = 0;
    script_ = false;
    play_ = play;
    running_ = true;
    struct Writer { ProfileRecorder* recorder; std::string project; bool child; std::uint64_t limit; };
    const auto run = [](void* arg) {
        std::unique_ptr<Writer> work(static_cast<Writer*>(arg));
        auto& recorder = *work->recorder;
        const auto result = recorder.write(std::move(work->project), work->child, work->limit);
        work.reset();
        recorder.result_.store(result, std::memory_order_release);
        recorder.running_.store(false, std::memory_order_release);  // Last access: files closed, writer state freed and result published.
    };
    auto* const work = new (std::nothrow) Writer{this, std::string(project), child, std::min(limit, kRecordingLimit)};
    if (work == nullptr || !launch(ThreadKind::Work, kJobWorkerStackBytes, run, work, thread_)) {
        delete work;
        core::stop_profile_stream();
        result_.store(RecordingEnd::WriteError, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        core::emit(core::Severity::Warning, "profiler", "Cannot start the recording thread");
        return false;
    }
    if (permanent_) detach_thread(thread_);
    return true;
}

void ProfileRecorder::end_session(bool scripts_only) noexcept {
    if (busy() && (!scripts_only || script_)) finish();
}

void ProfileRecorder::end_start() noexcept { until_.store(monotonic_ns() + 5'000'000'000LL, std::memory_order_release); }

void ProfileRecorder::finish(RecordingEnd reason) noexcept {
    auto before = RecordingEnd::Running;
    (void)request_.compare_exchange_strong(before, reason, std::memory_order_release);
}

RecordingEnd ProfileRecorder::write(std::string project, bool child, std::uint64_t limit) {
    core::mute_profile_writer();
    auto& sampler = memory_sampler();
    ThreadHandle memory;
    const auto start_samples = [&] {
        if (!memory.joinable && sampler.wanted.load())
            (void)start_thread_with_stack(ThreadKind::Work, kJobWorkerStackBytes, &MemorySampler::run, &sampler, memory);
    };
    const auto close_samples = [&] {
        {
            std::lock_guard lock(sampler.mutex);
            sampler.open = false;
        }
        start_samples();
        sampler.changed.notify_one();
        if (memory.joinable) join_thread(memory);
        if (sampler.wanted.exchange(false)) {
            sampler.requests = {};
            lost_.fetch_add(1, std::memory_order_relaxed);
        }
    };
    AppendFile file;
    HeldFolder root;
    std::string error;
    std::string batch(magic);
    put(batch, origin_);
    put(batch, wall_);
    bool ok = root.open(resolved_path(project),error) && root.make_below("cache/profiler",error) &&
              file.create_new_below(root.folder_path(),join("cache/profiler",file_name(path_)),error);
    const bool created = ok;
    std::uint64_t size = 0;
    bool stopped = false;
    std::int64_t full_at = -1, skipped = 0;
    auto end = RecordingEnd::Running;
    std::int64_t sample_at = origin_;
    while (ok) {
        const auto tick = monotonic_ns();
        if (!child && tick >= sample_at && limit >= (1ull << 20) && size + batch.size() + 320 + footer_space < limit) {
            sample_at = tick + 250'000'000;
            TracePacket point;
            point.kind = TraceKind::Memory;
            point.start = point.end = std::clamp(tick - origin_, std::int64_t{0}, day);
            point.value = static_cast<std::int64_t>(resident_bytes());
            std::copy_n("Resident", 9, point.name);
            encode(batch, point);
        }
        const auto until = until_.load(std::memory_order_acquire);
        if (!stopped) {
            end = request_.load(std::memory_order_acquire);
            if (end == RecordingEnd::Running && full_at >= 0 && !child && (!play_ || until != 0)) end = RecordingEnd::Limit;
            if (end == RecordingEnd::Running && until && monotonic_ns() >= until) end = RecordingEnd::Complete;
            if (end == RecordingEnd::Running) start_samples();
            else { close_samples(); core::seal_profile_stream(); stopped = true; }
        }
        TracePacket p;
        std::size_t count = 0;
        while (count < 8192 && core::read_profile_packet(p)) {
            ++count;
            if (p.end > core::now() || p.end < p.start || p.start < 0) {
                lost_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            p.start = std::clamp(p.start - offset_, std::int64_t{0}, day);
            p.end = std::clamp(p.end - offset_, p.start, day);
            if (p.kind == TraceKind::Gap) lost_.fetch_add(static_cast<std::uint64_t>(p.value), std::memory_order_relaxed);
            const bool essential = p.kind == TraceKind::Step || p.kind == TraceKind::Log ||
                                   p.kind == TraceKind::Heartbeat || (p.kind == TraceKind::Gap && std::string_view(p.area) == "Window");
            const auto reserve = essential ? 0 : std::min<std::uint64_t>(limit / 16, 2ull << 20);
            if (size + batch.size() + 320 + footer_space + reserve > limit) {
                if (full_at < 0) {
                    full_at = p.start;
                }
                ++skipped;
                lost_.fetch_add(1, std::memory_order_relaxed);
            } else encode(batch, p);
        }
        const bool done = stopped && count < 8192;
        if (done) {
            TracePacket footer;
            footer.kind = TraceKind::End;
            footer.start = footer.end = std::clamp(monotonic_ns() - origin_, std::int64_t{0}, day);
            if (skipped) {
                encode(batch, gap(std::min(full_at, footer.end), footer.end, skipped, "Recording size limit"));
                if (end == RecordingEnd::Complete) end = RecordingEnd::Limit;
            }
            footer.value = static_cast<std::int64_t>(end);
            encode(batch, footer);
        }
        if (!batch.empty()) {
            std::uint64_t available = 0;
            ok = free_disk_bytes(project, available) && available >= (64ull << 20) + batch.size() && file.write(batch);
            size += batch.size();
            batch.clear();
        }
        if (done) break;
        if (count < 8192) sleep_ns(2'000'000);
    }
    if (!stopped) close_samples();
    core::stop_profile_stream();
    file.close();
    if (!ok && created) (void)root.remove_below(join("cache/profiler",file_name(path_)), error);
    if (ok && !child) {
        CacheBudget budget;
        for (const auto& entry : cache_entries(project)) {
            if (budget.keep(entry.bytes,entry.play)) continue;
            const auto leaf = join("cache/profiler",file_name(entry.path));
            if (!root.remove_below(leaf,error)) { ++lost_; continue; }
            if (entry.child && !root.remove_below(leaf+".part",error)) ++lost_;
        }
    }
    if (!ok) ++lost_;
    return ok ? end : RecordingEnd::WriteError;
}
}  // namespace jage::platform
