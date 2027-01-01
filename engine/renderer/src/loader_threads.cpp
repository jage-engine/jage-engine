// source: own, manual 15 "Loader threads"
#include "loader_threads.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <numeric>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/file_reads.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {
LoaderThreads& Renderer::loader_threads() {
    if (loader_threads_ == nullptr) loader_threads_ = std::make_unique<LoaderThreads>(device_);
    return *loader_threads_;
}

LoaderThreads::LoaderThreads(rhi::Device& device)
    : room_(std::make_shared<LoadRoom>(free_beside(device))), uploads_(device.capabilities().binding == rhi::BindingModel::TextureSlots ? nullptr : std::make_unique<LoadUploads>(device, room_)), width_(std::max<std::uint32_t>(platform::usable_threads(), 2)) {}

LoaderThreads::~LoaderThreads() {
    {
        const std::lock_guard lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    for (const std::unique_ptr<Lane>& l : lanes_) if (l->thread.joinable) platform::join_thread(l->thread);
}

void LoaderThreads::start_lanes() {
    if (std::exchange(started_, true)) return;
    for (std::uint32_t i = 0, count = width_.threads(); i < count; ++i) {
        auto lane = std::make_unique<Lane>();
        lane->owner = this;
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, &LoaderThreads::lane_main, lane.get(), lane->thread)) break;
        lanes_.push_back(std::move(lane));
    }
    if (lanes_.empty()) core::emit(core::Severity::Warning, "renderer", "no loader thread started: the reader finishes every part itself");
}

std::size_t LoaderThreads::queue_width() {
    const std::lock_guard lock(mutex_);
    start_lanes();
    return lanes_.size();
}

std::size_t LoaderThreads::width() {
    const std::lock_guard lock(mutex_);
    start_lanes();
    return std::min<std::size_t>(width_.lanes(), lanes_.size());
}

LoaderThreads::Ahead LoaderThreads::ahead() {
    // as much as loading holds stays free, of what is asked ahead too
    const std::uint64_t free = room_->free().value_or(std::numeric_limits<std::uint64_t>::max());
    const std::lock_guard lock(mutex_);
    return {std::min(std::max(width_.ahead_bytes(), kSmallBytes), free / 2), width_.ahead_files()};
}

std::size_t LoaderThreads::ask(std::span<const std::string> files, Ahead most, std::span<std::uint64_t> asked) {
    const bool few = files.size() <= most.files;
    const std::size_t through = platform::read_ahead_files(files, few ? most.bytes : std::min(most.bytes, kSmallBytes), asked);
    if (few || through == 0 || through >= most.files) return through;
    // large ones: as many and as many bytes as the disk gives the most with
    const std::uint64_t bytes = std::accumulate(asked.begin(), asked.begin() + static_cast<std::ptrdiff_t>(through), std::uint64_t{0});
    if (bytes >= most.bytes) return through;
    const std::size_t more = static_cast<std::size_t>(most.files) - through;
    return through + platform::read_ahead_files(files.subspan(through, more), most.bytes - bytes, asked.subspan(through, more));
}

LoaderThreads::Coming& LoaderThreads::Coming::operator=(Coming&& o) noexcept {
    if (this == &o) return *this;
    end();
    loaders_ = std::exchange(o.loaders_, nullptr);
    of_ = std::exchange(o.of_, {});
    begun_ = std::exchange(o.begun_, false);
    return *this;
}

void LoaderThreads::Coming::begin() {
    if (loaders_ == nullptr || begun_) return;
    const std::lock_guard lock(loaders_->mutex_);
    begun_ = true;
    ++loaders_->documents_;
}

void LoaderThreads::Coming::rest() {
    if (!std::exchange(begun_, false)) return;
    const std::lock_guard lock(loaders_->mutex_);
    if (--loaders_->documents_ == 0 && loaders_->waiting_ != 0) loaders_->wake_.notify_all();
}

void LoaderThreads::Coming::end() {
    LoaderThreads* const loaders = std::exchange(loaders_, nullptr);
    if (loaders == nullptr) return;
    const std::lock_guard lock(loaders->mutex_);
    bool go = false;
    for (const std::shared_ptr<Gather>& g : of_) { --g->left; ++g->ended; go = go || due(*g); }
    of_.clear();
    if (std::exchange(begun_, false)) --loaders->documents_;
    if (loaders->waiting_ != 0 && (go || loaders->documents_ == 0)) loaders->wake_.notify_all();
}

// As many of its chunk's reads have to end as are left then: each ask holds half of what was open, and the last ones are few.
bool LoaderThreads::due(const Gather& of) { return of.asks < kAtOnce || of.ended >= of.left || of.files >= kTogether; }

bool LoaderThreads::waits(const Item& item) const {
    if (hurries_ != 0 || stop_) return false;
    return item.going || (!item.of.empty() && std::ranges::none_of(item.of, [](const std::shared_ptr<Gather>& g) { return due(*g); }));
}

void LoaderThreads::let_go(Item& item) {
    if (item.of.empty()) return;
    for (const std::shared_ptr<Gather>& g : item.of) g->files -= item.files.size();
    waiting_ -= item.files.size();
    item.of.clear();
}

// Parts that wait are passed by. With nothing else to do a loader sleeps on them only while a document is being read or an ask holds them.
std::size_t LoaderThreads::next() const {
    std::size_t at = 0;
    while (at < queue_.size() && waits(queue_[at])) ++at;
    if (at == 0 || (at < queue_.size() && !queue_[at].detail)) return at;
    if (documents_ != 0) return queue_.size();
    for (at = 0; at < queue_.size() && queue_[at].going;) ++at;
    return at < queue_.size() && queue_[at].detail ? queue_.size() : at;
}

bool LoaderThreads::part_due() const {
    return !queue_.empty() && (working_ < width_.lanes() || hurries_ != 0 || queue_.front().first) && next() < queue_.size();
}

bool LoaderThreads::before(const Item& a, const Item& b) {
    if (a.first != b.first) return a.first;
    if (a.first) return false;
    if (a.detail.has_value() != b.detail.has_value()) return !a.detail;
    if (a.detail && b.detail) {
        if (a.detail->priority != b.detail->priority) return a.detail->priority > b.detail->priority;
        if (a.detail->height != b.detail->height) return a.detail->height > b.detail->height;
    }
    return a.serial < b.serial;
}

void LoaderThreads::insert(Item item) {
    const auto at = std::lower_bound(queue_.begin(), queue_.end(), item, before);
    queue_.insert(at, std::move(item));
}

void LoaderThreads::apply_ranks() {
    if (ranks_.empty()) return;
    {
        const std::lock_guard lock(mutex_);
        bool moved = false;
        for (auto& item : queue_) {
            if (item.first || !item.detail) continue;
            const auto it = ranks_.find(item.part);
            if (it == ranks_.end() || !item.detail->moved(it->second)) continue;
            item.detail = it->second;
            moved = true;
        }
        if (moved) std::stable_sort(queue_.begin(), queue_.end(), before);
    }
    ranks_.clear();
}

void LoaderThreads::run(const void* part, Work work, std::vector<std::string> files, std::optional<Detail> detail, const std::atomic<bool>* wanted, Gathers of) {
    if (files.empty()) of.clear();
    Item item{part, std::move(work), false, std::move(files), 0, 0, platform::CallMarks::current(), platform::folder_time(), detail, wanted, std::move(of)};
    bool queued = false, all = false;  // all: so many wait that they wait no longer
    {
        const std::lock_guard lock(mutex_);
        start_lanes();
        queued = !lanes_.empty();
        if (queued) {
            item.serial = ++serial_;
            not_asked_ += item.files.size();
            if (!item.of.empty()) waiting_ += item.files.size();
            for (const std::shared_ptr<Gather>& g : item.of) all = (g->files += item.files.size()) >= kTogether || all;
            insert(std::move(item));
        }
    }
    if (all) wake_.notify_all();
    else if (queued) wake_.notify_one();
    if (queued) return;
    std::optional<LoadUploads::Batch> batch;
    if (uploads_ != nullptr) batch.emplace(*uploads_);
    run_item(item, batch ? &*batch : nullptr);
    if (batch) submit(*batch);
}

void LoaderThreads::also(const void* part, const Gathers& of) {
    const std::lock_guard lock(mutex_);
    std::size_t seen = 0;
    for (auto i = queue_.begin(); i != queue_.end() && seen < waiting_; ++i) {
        if (i->of.empty()) continue;
        seen += i->files.size();
        if (i->part != part) continue;
        if (of.empty()) let_go(*i);
        for (const std::shared_ptr<Gather>& g : of) {
            if (std::ranges::find(i->of, g) != i->of.end()) continue;
            g->files += i->files.size();
            i->of.push_back(g);
        }
        if (!waits(*i)) wake_.notify_all();
        return;
    }
}

void LoaderThreads::open(const Gathers& of) {
    const std::lock_guard lock(mutex_);
    for (const std::shared_ptr<Gather>& g : of) g->ended = std::max(g->ended, g->left);
    if (waiting_ != 0) wake_.notify_all();
}

// What the next parts read, together: a disk that seeks gives it in few reads, and each part finds its bytes there or on their way.
bool LoaderThreads::ask_ahead(std::unique_lock<std::mutex>& lock, std::size_t taken) {
    const Ahead most{std::max(width_.ahead_bytes(), kSmallBytes), width_.ahead_files()};
    // beside another ask only what chunks gathered goes: the other one holds none of that
    const bool beside = asking_;
    if (not_asked_ == 0 || ahead_ > most.bytes / 2 || (beside && queue_[taken].of.empty())) return false;
    // a part that is taken although it waits: the files of its chunk go with it
    if (waits(queue_[taken]))
        for (const std::shared_ptr<Gather>& g : queue_[taken].of) g->ended = std::max(g->ended, g->left);
    std::vector<std::string> files;
    std::vector<std::uint64_t> of, asked;
    std::vector<Item*> gathered;
    Gathers opened;
    for (auto i = queue_.begin(); i != queue_.end() && files.size() < most.reach(); ++i) {
        if (i->out || waits(*i) || (beside && i->of.empty()) || (i->wanted && !i->wanted->load(std::memory_order_acquire))) continue;
        for (const std::string& f : i->files) { files.push_back(f); of.push_back(i->serial); }
        i->out = !i->files.empty();
        if (i->of.empty()) continue;
        gathered.push_back(&*i);
        for (const std::shared_ptr<Gather>& g : i->of) if (due(*g) && std::ranges::find(opened, g) == opened.end()) opened.push_back(g);
    }
    if (files.empty()) return false;
    for (Item* const i : gathered) {
        i->going = std::ranges::all_of(i->of, [](const std::shared_ptr<Gather>& g) { return g->asks >= kAtOnce; });
        let_go(*i);
    }
    for (const std::shared_ptr<Gather>& g : opened) { ++g->asks; g->ended = 0; }
    asked.resize(files.size());
    if (!beside) asking_ = true;
    const std::uint64_t held = ahead_;
    lock.unlock();
    std::uint64_t limit = std::min(most.bytes, room_->free().value_or(most.bytes) / 2);
    if (beside) limit = std::min(limit, held + std::min(kSmallBytes, limit));  // the other one may take all the rest
    std::size_t through = limit > held ? ask(files, {limit - held, most.files}, asked) : 0;
    if (through == 0) through = files.size();  // the tree has no such read
    std::unordered_map<std::uint64_t, std::pair<std::size_t, std::uint64_t>> done;  // by part: its files and their bytes
    for (std::size_t i = 0; i < files.size(); ++i) {
        auto& d = done[of[i]];
        if (i < through) { ++d.first; d.second += asked[i]; }
    }
    lock.lock();
    if (!beside) asking_ = false;
    if (!gathered.empty()) wake_.notify_all();  // the loaders that slept on them
    for (auto i = queue_.begin(); i != queue_.end() && !done.empty(); ++i) {
        const auto d = done.find(i->serial);
        if (d == done.end()) continue;
        i->out = i->going = false;
        i->files.erase(i->files.begin(), i->files.begin() + static_cast<std::ptrdiff_t>(d->second.first));
        not_asked_ -= d->second.first;
        i->ahead += d->second.second;
        ahead_ += d->second.second;
        done.erase(d);
    }
    return true;
}

void LoaderThreads::first(const void* part) {
    const std::lock_guard lock(mutex_);
    const auto it = std::find_if(queue_.begin(), queue_.end(), [part](const Item& i) { return i.part == part && !i.first; });
    if (it == queue_.end()) return;
    Item item = std::move(*it);
    queue_.erase(it);
    let_go(item);
    item.going = false;
    item.first = true;
    queue_.insert(std::find_if(queue_.begin(), queue_.end(), [](const Item& i) { return !i.first; }), std::move(item));
    wake_.notify_one();
}

void LoaderThreads::pace(Pace p) {
    const std::lock_guard lock(mutex_);
    pace_ = p;
}

void LoaderThreads::submit(LoadUploads::Batch& batch) {
    (void)batch.submit();
    { const std::lock_guard lock(mutex_); }  // a waiter is between its look at the ticket and its wait, or sees the new state
    submitted_.notify_all();
}

void LoaderThreads::wait(const LoadUploads::Ticket& ticket) {
    if (uploads_ == nullptr) return;
    if (ticket.state() == UploadState::Open) {
        const core::LoadWait here("the work of a load");
        std::unique_lock lock(mutex_);
        // a batch that made room submitted itself and told nobody
        while (!submitted_.wait_for(lock, std::chrono::milliseconds(1), [&] { return ticket.state() != UploadState::Open; })) {}
    }
    (void)uploads_->wait(ticket);
}

void LoaderThreads::run_item(Item& item, LoadUploads::Batch* batch) {
    JAGE_PROFILE_ZONE("loader.part", "renderer");
    const jobs::BackgroundScope background;
    const platform::FolderTimeScope folder(item.folder_time);
    const platform::CallMarksScope as_submitter(std::move(item.marks));
    item.work(batch, item.first ? LoadUploads::Wait::First : LoadUploads::Wait::Yes);
    item.work = nullptr;
}

void LoaderThreads::lane_main(void* arg) {
    Lane& lane = *static_cast<Lane*>(arg);
    LoaderThreads& self = *lane.owner;
    platform::set_current_thread_name("jage-loader");
    std::optional<LoadUploads::Batch> batch;
    if (self.uploads_ != nullptr) batch.emplace(*self.uploads_);
    platform::ThreadPriority level = platform::ThreadPriority::Normal;
    std::unique_lock lock(self.mutex_);
    lane.ref = platform::current_thread_ref();
    for (;;) {
        if (self.next() == self.queue_.size() && !self.stop_) self.width_.idled();
        self.wake_.wait(lock, [&self] { return self.part_due() || (self.stop_ && self.queue_.empty()); });
        if (self.queue_.empty()) return;
        ++self.working_;
        std::size_t at = self.next();
        while (self.ask_ahead(lock, at)) {  // others took parts meanwhile; what a chunk gathered goes with an ask, never alone
            at = self.next();
            if (at == self.queue_.size() || self.queue_[at].of.empty()) break;
        }
        if (at == self.queue_.size()) { --self.working_; continue; }
        Item item = std::move(self.queue_[at]);
        self.queue_.erase(self.queue_.begin() + static_cast<std::ptrdiff_t>(at));
        for (const std::shared_ptr<Gather>& g : item.of) if (g->asks < kAtOnce) { ++g->asks; g->ended = 0; }  // the disk has enough to do: its own read counts as an ask
        self.let_go(item);
        self.not_asked_ -= item.files.size();
        const platform::ThreadPriority wanted = self.pace_ == Pace::Covered || self.hurries_ != 0 ? platform::ThreadPriority::Normal : platform::ThreadPriority::Low;
        lock.unlock();
        if (wanted != level && platform::set_current_thread_priority(wanted)) level = wanted;
        const std::int64_t begun = platform::monotonic_ns(), cpu = platform::thread_cpu_ns();
        const platform::FileReads before = platform::thread_file_reads();
        run_item(item, batch ? &*batch : nullptr);
        if (batch) self.submit(*batch);  // no finished part waits for the next one's work
        const std::int64_t now = platform::monotonic_ns();
        const platform::FileReads read = platform::thread_file_reads();
        const LoadWidth::Part part{now - begun, platform::thread_cpu_ns() - cpu, read.bytes - before.bytes, read.files - before.files};
        lock.lock();
        self.ahead_ -= item.ahead;
        --self.working_;
        const std::uint32_t lanes = self.width_.lanes();
        self.width_.ended(part, now);
        if (self.width_.lanes() > lanes || self.stop_) self.wake_.notify_all();
    }
}

LoadClaims::Open& LoadClaims::open(std::uint64_t id) {
    if (open_.size() >= sweep_at_) {
        std::erase_if(open_, [](const auto& o) { return o.second.loads.expired() && o.second.uses.expired(); });
        sweep_at_ = std::max<std::size_t>(1024, 2 * open_.size());
    }
    return open_[id];
}

LoadClaims::Claim LoadClaims::ask(std::uint64_t id, const core::Sha256& content, std::weak_ptr<const void>& other, bool& bound) {
    const std::lock_guard lock(mutex_);
    Open& o = open(id);
    const bool loading = !o.loads.expired() && o.content == content;
    bound = !loading && !o.uses.expired() && o.used == content;
    if (loading || bound) {
        other = bound ? o.uses : o.loads;
        return nullptr;
    }
    auto claim = std::make_shared<const int>(0);
    o.content = content;
    o.loads = claim;
    return claim;
}

LoadClaims::Claim LoadClaims::use(std::uint64_t id, bool loaded) {
    const std::lock_guard lock(mutex_);
    Open& o = open(id);
    Claim held = o.uses.lock();
    if (held == nullptr) {
        held = std::make_shared<const int>(0);
        o.uses = held;
        o.used = {};
    }
    if (loaded) o.used = o.content;
    return held;
}

bool LoadClaims::used(std::uint64_t id) const {
    const std::lock_guard lock(mutex_);
    const auto it = open_.find(id);
    return it != open_.end() && !it->second.uses.expired();
}

LoaderThreads::Hurry::Hurry(LoaderThreads& threads) : threads_(threads) {
    const int level = platform::current_thread_level();
    const std::lock_guard lock(threads_.mutex_);
    ++threads_.hurries_;
    loans_.resize(threads_.lanes_.size());
    for (std::size_t i = 0; i < loans_.size(); ++i) if (threads_.lanes_[i]->ref != 0) (void)platform::lend_priority(threads_.lanes_[i]->ref, level, loans_[i]);
    threads_.wake_.notify_all();
}

LoaderThreads::Hurry::~Hurry() {
    const std::lock_guard lock(threads_.mutex_);
    --threads_.hurries_;
    for (std::size_t i = 0; i < loans_.size(); ++i) if (loans_[i].held) platform::return_priority(threads_.lanes_[i]->ref, loans_[i]);
}

}  // namespace jage::renderer
