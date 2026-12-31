// source: own, manual 05 "Loading side by side"
#include "jage/jobs/load_room.hpp"

#include <algorithm>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>

#include "jage/jobs/jobs.hpp"
#include "jage/jobs/load_width.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/file_reads.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::jobs {
namespace {
constexpr std::uint64_t kNobody = std::numeric_limits<std::uint64_t>::max();
constinit std::atomic<std::uint64_t> g_free_for_test{kNobody};
}  // namespace

void LoadRoom::set_free_for_test(std::optional<std::uint64_t> bytes) noexcept { g_free_for_test.store(bytes.value_or(kNobody), std::memory_order_relaxed); }

LoadRoom::LoadRoom() : free_now_([] { return platform::free_memory_bytes(); }) {}

void LoadRoom::sub(std::uint64_t bytes) noexcept {
    std::uint64_t now = held_.load(std::memory_order_relaxed);
    while (!held_.compare_exchange_weak(now, now - std::min(now, bytes), std::memory_order_relaxed)) {}
    if (bytes != 0 && full_.load(std::memory_order_acquire)) {
        until_.store(0, std::memory_order_relaxed);
        full_.store(false, std::memory_order_release);
    }
}

LoadRoom::Answer LoadRoom::look(std::uint64_t bytes) const noexcept {
    const std::uint64_t held = this->held(), want = held + std::min(bytes, kNobody - held);
    const bool full = full_.load(std::memory_order_acquire);
    if (want <= until_.load(std::memory_order_relaxed)) return Answer::Fits;
    return full ? Answer::Full : Answer::Ask;
}

std::optional<std::uint64_t> LoadRoom::free() const {
    const std::uint64_t told = g_free_for_test.load(std::memory_order_relaxed);
    return told != kNobody ? std::optional(told) : free_now_();
}

void LoadRoom::ask(std::uint64_t bytes) {
    const std::uint64_t held = this->held(), want = held + std::min(bytes, kNobody - held);
    const std::uint64_t free = this->free().value_or(kNobody);
    until_.store(std::min(free, want > kNobody / 2 ? kNobody : 2 * want), std::memory_order_relaxed);
    full_.store(want > free, std::memory_order_release);
}

bool LoadRoom::fits(std::uint64_t bytes) {
    if (look(bytes) == Answer::Ask) ask(bytes);
    return look(bytes) == Answer::Fits;
}

std::uint64_t run_in_room(LoadRoom& room, const RoomedWork& work) {
    std::mutex mutex;
    std::size_t next = 0, at_work = 0, away = 0;
    std::uint64_t held = 0, peak = 0;
    bool ended = false;
    Counter done;
    std::function<void()> lane;
    const auto send = [&] { run(JobDesc{.name = work.name, .subsystem = work.subsystem, .fn = [&lane] { lane(); }, .signal = &done, .top_level = true}); };
    lane = [&] {
        std::unique_lock lock(mutex);
        while (next < work.count && !ended) {
            const std::size_t i = next;
            const std::uint64_t bytes = work.bytes(i);
            // no room: this one goes, and comes back with the next piece that ends
            if (at_work != 0 && !room.fits(bytes)) { ++away; return; }
            if (work.go_on && !work.go_on(i)) { ended = true; return; }
            ++next;
            ++at_work;
            room.add(bytes);
            held += bytes;
            peak = std::max(peak, held);
            lock.unlock();
            work.one(i);
            lock.lock();
            --at_work;
            held -= bytes;
            room.sub(bytes);
            for (; away != 0; --away) send();
        }
    };
    // a thread outside the pool leaves one worker to the frames that run meanwhile, and works in its place
    const unsigned workers = worker_count(), lanes = current_worker() == 0 ? workers : workers - std::min(workers, 1u);
    for (std::size_t i = std::min<std::size_t>(work.count, std::max(lanes, 1u)); i != 0; --i) send();
    wait(done);
    return peak;
}

namespace {
struct InOrder {
    enum class State : std::uint8_t { Open, Begun, Made };
    struct Piece { State state = State::Open; std::uint64_t holds = 0, ahead = 0; };

    InOrder(LoadRoom& r, const OrderedWork& w, unsigned threads) : room(r), work(w), pieces(w.count), width(threads) {}

    LoadRoom& room;             // this and the work are the caller's: untouched once closed
    const OrderedWork& work;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Piece> pieces;
    std::size_t next = 0;       // the first piece nobody has begun
    LoadWidth width;
    std::uint32_t at_work = 0, sent = 0, most = 0;
    std::uint64_t held = 0, peak = 0;
    bool closed = false;
    std::uint32_t calls = 0;    // lanes due that no thread of the run's own has taken up yet
    std::condition_variable called;
    std::size_t asked = 0, asked_files = 0;  // the first piece the disk was not asked for whole, and how many of its files it was
    std::uint64_t ahead = 0;    // asked for and not made yet
    bool asking = false;

    // Under the mutex. The piece the caller waits for goes whatever is free.
    [[nodiscard]] bool may_begin(bool awaited) { return !closed && next < pieces.size() && (awaited || (at_work < width.lanes() && room.fits(work.bytes(next)))); }
    [[nodiscard]] std::uint32_t lanes_due() const {
        if (closed || next == pieces.size() || room.look(work.bytes(next)) == LoadRoom::Answer::Full) return 0;
        const std::size_t wanted = std::min<std::size_t>(pieces.size() - next, width.lanes() - 1);  // the caller is one of them
        return static_cast<std::uint32_t>(wanted - std::min<std::size_t>(wanted, sent));
    }
    void hold(std::uint64_t bytes) { room.add(bytes); held += bytes; peak = std::max(peak, held); }
    void let_go(std::uint64_t bytes) { room.sub(bytes); held -= bytes; }

    // What the next pieces read, in few reads where the files lie packed; a folder on disk has no such read.
    void ask_ahead(std::unique_lock<std::mutex>& lock) {
        const std::uint64_t bytes = width.ahead_bytes(), count = width.ahead_files();
        if (!work.files || asking || asked >= pieces.size() || ahead > bytes / 2) return;
        if (asked < next) { asked = next; asked_files = 0; }
        std::vector<std::string> files;
        std::vector<std::size_t> of;
        for (std::size_t i = asked; i < pieces.size() && files.size() < count; ++i) {
            const std::size_t before = files.size();
            work.files(i, files);
            if (i == asked) files.erase(files.begin() + static_cast<std::ptrdiff_t>(before), files.begin() + static_cast<std::ptrdiff_t>(before + std::min(asked_files, files.size() - before)));
            of.resize(files.size(), i);
        }
        if (files.empty()) { asked = pieces.size(); return; }
        std::vector<std::uint64_t> sizes(files.size());
        asking = true;
        const std::uint64_t before = ahead;
        lock.unlock();
        const std::uint64_t limit = std::min(bytes, room.free().value_or(bytes) / 2);
        const std::size_t through = limit > before ? platform::read_ahead_files(files, limit - before, sizes) : 0;
        lock.lock();
        asking = false;
        if (through == 0) { if (limit > before) asked = pieces.size(); return; }
        for (std::size_t i = 0; i < through; ++i) {
            if (of[i] != asked) { asked = of[i]; asked_files = 0; }
            ++asked_files;
            if (pieces[of[i]].state != State::Open) continue;
            pieces[of[i]].ahead += sizes[i];
            ahead += sizes[i];
        }
        if (through == files.size()) { asked = of.back() + 1; asked_files = 0; }
    }

    void make_next(std::unique_lock<std::mutex>& lock) {
        Piece& piece = pieces[next];
        const std::size_t i = next++;
        piece.state = State::Begun;
        most = std::max(most, ++at_work);
        ask_ahead(lock);
        const std::uint64_t making = work.bytes(i);
        hold(making);
        lock.unlock();
        const std::int64_t begun = platform::monotonic_ns(), cpu = platform::thread_cpu_ns();
        const platform::FileReads before = platform::thread_file_reads();
        const std::uint64_t holds = work.make(i);
        const std::int64_t now = platform::monotonic_ns();
        const platform::FileReads read = platform::thread_file_reads();
        const LoadWidth::Part part{now - begun, platform::thread_cpu_ns() - cpu, read.bytes - before.bytes, read.files - before.files};
        lock.lock();
        hold(holds);
        let_go(making);
        ahead -= piece.ahead;
        piece = {State::Made, holds, 0};
        --at_work;
        width.ended(part, now);
        changed.notify_one();
    }

    // One piece where one may begin; gives how many lanes are due after it.
    [[nodiscard]] std::uint32_t lane(std::unique_lock<std::mutex>& lock) {
        if (may_begin(false)) make_next(lock);
        else if (at_work < width.lanes()) width.idled();
        --sent;
        const std::uint32_t more = lanes_due();
        sent += more;
        return more;
    }

    void call(std::uint32_t lanes, std::uint32_t awake) {
        calls += lanes;
        for (; lanes > awake; --lanes) called.notify_one();
    }
    // A thread of the run's own, where no pool stands to take the lanes.
    static void own_thread(void* self) {
        platform::set_current_thread_name("jage-load");
        InOrder& s = *static_cast<InOrder*>(self);
        std::unique_lock lock(s.mutex);
        for (;;) {
            s.called.wait(lock, [&s] { return s.closed || s.calls != 0; });
            if (s.closed) return;
            --s.calls;
            s.call(s.lane(lock), 1);  // the first is this thread's
        }
    }
};

void send_lanes(const std::shared_ptr<InOrder>& s, std::string_view name, std::string_view subsystem, std::uint32_t lanes);

// One piece and then the worker is free again: what else is queued goes between two pieces.
void lane_of(const std::shared_ptr<InOrder>& s, std::string_view name, std::string_view subsystem) {
    std::unique_lock lock(s->mutex);
    const std::uint32_t more = s->lane(lock);
    lock.unlock();
    send_lanes(s, name, subsystem, more);
}

void send_lanes(const std::shared_ptr<InOrder>& s, std::string_view name, std::string_view subsystem, std::uint32_t lanes) {
    if (lanes == 0) return;
    const BackgroundScope beside;  // never on the thread that runs the frames
    for (; lanes != 0; --lanes) run(JobDesc{.name = name, .subsystem = subsystem, .fn = [s, name, subsystem] { lane_of(s, name, subsystem); }});
}
}  // namespace

OrderedRun run_in_order(LoadRoom& room, const OrderedWork& work) {
    // the caller makes pieces too; worker 0 takes no lane. A command line and an editor without a window run no pool
    const bool pool = started();
    const unsigned workers = pool ? worker_count() : work.count > 1 ? pool_size(pool_inputs()) : 1, self = current_worker();
    const unsigned threads = workers <= 1 ? 1 : workers - (self != 0 && self != ~0u ? 1 : 0);
    const auto s = std::make_shared<InOrder>(room, work, threads);
    OrderedRun out;
    std::vector<platform::ThreadHandle> own(pool || threads <= 1 ? 0 : std::min<std::size_t>(threads, work.count) - 1);
    for (platform::ThreadHandle& t : own) if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &InOrder::own_thread, s.get(), t)) break;
    std::unique_lock lock(s->mutex);
    for (std::size_t i = 0; i < work.count; ++i) {
        const std::int64_t began = platform::monotonic_ns();
        const std::uint32_t lanes = threads > 1 ? s->lanes_due() : 0;
        if (lanes != 0) {
            s->sent += lanes;
            if (pool) {
                lock.unlock();
                send_lanes(s, work.name, work.subsystem, lanes);
                lock.lock();
            } else {
                s->call(lanes, 0);
            }
        }
        while (s->pieces[i].state != InOrder::State::Made) {
            if (s->may_begin(s->next == i)) s->make_next(lock);
            else s->changed.wait(lock);
        }
        lock.unlock();
        out.made_ns += platform::monotonic_ns() - began;
        const bool go_on = work.take(i);
        lock.lock();
        s->let_go(std::exchange(s->pieces[i].holds, 0));
        if (!go_on) break;
    }
    s->closed = true;
    s->called.notify_all();
    s->changed.wait(lock, [&s] { return s->at_work == 0; });
    lock.unlock();
    for (platform::ThreadHandle& t : own) if (t.joinable) platform::join_thread(t);
    lock.lock();
    room.sub(std::exchange(s->held, 0));
    out.peak_bytes = s->peak;
    out.threads = s->most;
    return out;
}

}  // namespace jage::jobs
