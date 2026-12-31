// The client's content patch: the server's release, the updater on a thread of its own, the patched table mounted between frames.
#include "jage/persist/client_content.hpp"

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <mutex>

#include "jage/build/build.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/session.hpp"
#include "jage/sim/sim.hpp"

namespace jage::persist {
namespace {

using core::json::Object;
using core::json::Value;

bool same(const ContentRelease& a, const ContentRelease& b) { return a.sequence == b.sequence && std::memcmp(a.world, b.world, 32) == 0; }

std::string hex_of(const std::uint8_t (&w)[32]) {
    core::Sha256 h;
    std::memcpy(h.bytes.data(), w, 32);
    return h.hex();
}

}  // namespace

// The fetch thread: check, download, the world checked and the release staged; after the frame activated it, the sweep.
struct ClientContent::Fetch {
    platform::ThreadHandle thread{};
    bool started = false;
    std::string origin;
    std::uint64_t want = 0;
    const ClientContent* owner = nullptr;
    Updater* updater = nullptr;
    UpdatePlan plan;
    StagedRelease staged;
    std::unique_ptr<streaming::WorldIndex> index;  // the release's world index and its version, parsed on this thread
    std::shared_ptr<assets::Database> database;
    core::Sha256 world{};
    std::vector<std::string> changed;  // the paths it changes or adds; after the activation the frame's previous list, freed here
    std::string note;
    std::uint64_t bytes = 0;
    std::string error;
    bool ok = false;
    bool decided = false;  // the frame thread's: it took the staged release or saw it cancelled
    std::int64_t ns = 0;
    std::atomic<bool> done{false}, cancel{false}, ready{false};
    std::mutex mutex;
    std::condition_variable wake;
    bool activated = false;  // under mutex: the frame activated the staged release
    std::atomic<ContentState>* state = nullptr;

    void stop() {
        {
            const std::lock_guard lock(mutex);
            cancel.store(true);
        }
        wake.notify_one();
    }

    void sweep_after_activation() {
        {
            std::unique_lock lock(mutex);
            ready.store(true, std::memory_order_release);
            wake.wait(lock, [this] { return activated || cancel.load(); });
            if (!activated) return;
        }
        updater->sweep();
    }

    static void main(void* self) {
        Fetch& f = *static_cast<Fetch*>(self);
        platform::set_current_thread_name("jage-content-fetch");
        const std::int64_t t0 = platform::monotonic_ns();
        f.ok = f.updater->check(f.origin, f.plan, f.error);
        if (f.ok && f.want != 0 && f.plan.sequence != f.want) {
            f.ok = false;
            f.error = "the origin " + f.origin + " serves release " + std::to_string(f.plan.sequence) + ", the server runs release " + std::to_string(f.want);
        }
        f.updater->set_cancel(&f.cancel);
        if (f.ok) f.ok = f.updater->download(f.plan, f.error);
        f.updater->set_cancel(nullptr);
        if (f.ok && !f.cancel.load()) f.ok = f.owner->check_release(f.plan, f.index, f.world, f.error);
        if (f.ok && !f.cancel.load()) {
            const auto prepare = [&] {
                const auto& open = f.owner->options_.open_database;
                if (!open) return true;
                JAGE_PROFILE_ZONE("persist.client.assets", "persist");
                f.database = open();
                if (f.database) return !f.cancel.load();
                f.error = "the asset database of release " + std::to_string(f.plan.sequence) + " did not open";
                return false;
            };
            f.ok = f.updater->stage(f.plan, f.staged, f.error, prepare);
        }
        f.bytes = f.plan.fetch_bytes;
        if (f.ok && f.staged.valid()) {
            f.changed = f.plan.changed;
            f.changed.insert(f.changed.end(), f.plan.added.begin(), f.plan.added.end());
            f.note = "the client runs release " + std::to_string(f.plan.sequence) + " (" + std::to_string(f.changed.size()) + " paths changed)";
        }
        f.ns = platform::monotonic_ns() - t0;
        if (f.ok && !f.cancel.load()) f.state->store(ContentState::Fetched);
        if (f.ok && f.staged.valid()) f.sweep_after_activation();
        // whatever the frame did not take is freed here, never on the frame
        f.staged = StagedRelease{};
        f.plan = UpdatePlan{};
        f.changed = {};
        f.index.reset();
        f.database.reset();
        f.done.store(true, std::memory_order_release);
    }
};

core::Sha256 world_version(const streaming::WorldIndex& index) {
    core::Sha256Stream h;
    h.update(std::string_view("jage-world-version 1\n"));
    const streaming::GridLookup& g = index.grid();
    const double grid[3] = {g.origin_x, g.origin_z, g.cell};
    const std::int32_t cells[2] = {g.nx, g.nz};
    h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(grid), sizeof grid));
    h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(cells), sizeof cells));
    for (std::uint32_t u = 0; u < index.unit_count(); ++u) {
        h.update(index.unit_name(u));
        h.update(std::string_view("\0", 1));
        const streaming::ChunkRecord& r = index.record(index.unit_chunk(u));
        const std::uint32_t layer = index.unit_layer(u);
        h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&layer), sizeof layer));
        h.update(std::span<const std::uint8_t>(r.digest, sizeof r.digest));
        const std::uint8_t present = index.unit_present(u) ? 1 : 0;
        h.update(std::span<const std::uint8_t>(&present, 1));
    }
    return h.finish();
}

std::string world_index_path(std::string_view content_root, std::string_view world) {
    return platform::join(platform::join(platform::join(content_root, "streaming"), world), "world.jageworld");
}

std::string_view content_state_name(ContentState s) noexcept {
    switch (s) {
    case ContentState::Current: return "current";
    case ContentState::Fetching: return "fetching";
    case ContentState::Fetched: return "fetched";
    case ContentState::Failed: return "failed";
    }
    return "current";
}

ClientContent::ClientContent(ClientContentOptions options) : options_(std::move(options)) {
    UpdaterOptions uo;
    uo.base = options_.base;
    uo.content_root = options_.content_root;
    uo.trusted_key = options_.trusted_key.empty() ? build::trusted_manifest_key() : options_.trusted_key;
    uo.cache = options_.cache;
    uo.platform = options_.platform.empty() ? build::host_platform() : options_.platform;
    uo.after_step = options_.after_step;
    updater_ = std::make_unique<Updater>(uo);
}

ClientContent::~ClientContent() {
    if (fetch_) fetch_->stop();
    join();
}

void ClientContent::join() {
    if (fetch_ && fetch_->started) platform::join_thread(fetch_->thread);
    fetch_.reset();
}

void ClientContent::start_fetch(std::uint64_t want) {
    fetch_ = std::make_unique<Fetch>();
    fetch_->origin = options_.origin;
    fetch_->want = want;
    fetch_->owner = this;
    fetch_->updater = updater_.get();
    fetch_->state = &state_;
    state_.store(ContentState::Fetching);
    ++counters_.fetches;
    fetch_->started = platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, &Fetch::main, fetch_.get(), fetch_->thread);
    if (!fetch_->started) {
        fetch_.reset();
        fail("the content fetch thread did not start");
    }
}

void ClientContent::fail(std::string why) {
    state_.store(ContentState::Failed);
    error_ = std::move(why);
    ++counters_.failed;
    next_retry_ = platform::monotonic_ns() + static_cast<std::int64_t>(options_.retry_seconds * 1e9);
    core::emit(core::Severity::Error, "persist", "the client's content release: " + error_);
}

bool ClientContent::refresh_world(std::string& error) {
    running_.sequence = updater_->sequence();
    std::memset(running_.world, 0, 32);
    if (options_.world.empty()) return true;
    streaming::WorldIndex index;
    if (!streaming::WorldIndex::read(world_index_path(options_.content_root, options_.world), index, error)) { error = "world " + options_.world + ": " + error; return false; }
    const core::Sha256 v = world_version(index);
    std::memcpy(running_.world, v.bytes.data(), 32);
    return true;
}

// The release's world index parses and keeps the running world's grid and chunks, checked before it is staged; parsed with its version.
bool ClientContent::check_release(const UpdatePlan& plan, std::unique_ptr<streaming::WorldIndex>& out, core::Sha256& version, std::string& error) const {
    out.reset();
    version = core::Sha256{};
    if (options_.world.empty() || plan.up_to_date) return true;
    const std::string path = "streaming/" + options_.world + "/world.jageworld";
    std::vector<std::uint8_t> bytes;
    bool from_base = false;
    if (!updater_->read_planned(plan, path, bytes, from_base, error)) {
        if (!from_base) {
            error = "release " + std::to_string(plan.sequence) + ": " + error;
            return false;
        }
        if (!updater_->read_base(path, bytes)) { error = "release " + std::to_string(plan.sequence) + ": the base's index of world " + options_.world + " does not read"; return false; }
    }
    auto parsed = std::make_unique<streaming::WorldIndex>();
    streaming::WorldIndex& next = *parsed;
    streaming::WorldIndex now;
    if (!streaming::WorldIndex::parse(bytes, next, error)) { error = "release " + std::to_string(plan.sequence) + ", the index of world " + options_.world + ": " + error; return false; }
    if (!streaming::WorldIndex::read(world_index_path(options_.content_root, options_.world), now, error)) { error = "world " + options_.world + ": " + error; return false; }
    const streaming::GridLookup& a = now.grid();
    const streaming::GridLookup& b = next.grid();
    if (next.unit_count() != now.unit_count() || next.chunk_count() != now.chunk_count() || a.nx != b.nx || a.nz != b.nz || a.cell != b.cell || a.origin_x != b.origin_x || a.origin_z != b.origin_z) {
        error = "release " + std::to_string(plan.sequence) + " changes the grid and chunks of world " + options_.world + ": that is a build patch";
        return false;
    }
    // the packages the running world streams: the client's, or the server's in a build without client packages
    const streaming::PackageTarget target = now.has_target(streaming::PackageTarget::Client) ? streaming::PackageTarget::Client : streaming::PackageTarget::Server;
    if (!next.has_target(target)) {
        error = "release " + std::to_string(plan.sequence) + " names no " + std::string(streaming::target_name(target)) + " packages of world " + options_.world;
        return false;
    }
    version = world_version(next);
    out = std::move(parsed);
    return true;
}

bool ClientContent::open(std::string& error) {
    JAGE_PROFILE_ZONE("persist.client.open", "persist");
    std::string why;
    if (!updater_->resume(options_.origin, counters_.resumed, why) && counters_.resumed.applied) {
        // never the base release in silence: the client runs no world until the release is whole again
        error = "the content release " + std::to_string(counters_.resumed.sequence) + " kept in " + options_.cache + " is incomplete: " + why;
        core::emit(core::Severity::Error, "persist", error);
        return false;
    }
    if (!why.empty() && !counters_.resumed.applied) core::emit(core::Severity::Warning, "persist", "the client's content: " + why);
    if (counters_.resumed.refetched != 0)
        core::emit(core::Severity::Warning, "persist", "the client fetched " + std::to_string(counters_.resumed.refetched) + " damaged or missing packages of release " + std::to_string(counters_.resumed.sequence) + " again");
    return refresh_world(error);
}

bool ClientContent::take_newest(std::string& error) {
    JAGE_PROFILE_ZONE("persist.client.take", "persist");
    if (options_.origin.empty()) return true;
    UpdatePlan plan;
    if (!updater_->check(options_.origin, plan, error)) return false;
    if (plan.up_to_date || plan.sequence <= running_.sequence) return true;
    const std::uint64_t bytes = plan.fetch_bytes;
    std::unique_ptr<streaming::WorldIndex> index;
    core::Sha256 version;
    if (!updater_->download(plan, error) || !check_release(plan, index, version, error) || !updater_->apply(plan, error) || !refresh_world(error)) return false;
    counters_.fetched_bytes += bytes;
    ++counters_.applied;
    core::emit(core::Severity::Info, "persist", "the client took release " + std::to_string(running_.sequence) + " from " + options_.origin + " before its world");
    return true;
}

void ClientContent::announce(const ContentRelease& release) {
    const bool news = !same(release, wanted_);
    wanted_ = release;
    if (same(release, running_) || release.sequence < running_.sequence) return;
    if (release.sequence == running_.sequence) {
        if (news) fail("the server runs release " + std::to_string(release.sequence) + " of another world than this client's (world version " + hex_of(release.world).substr(0, 12) + ")");
        return;
    }
    if (fetch_) {
        // one fetch at a time on the updater: a superseded one stops between packages and poll starts the wanted one
        if (fetch_->want != release.sequence) fetch_->stop();
        return;
    }
    if (options_.origin.empty()) {
        if (news) fail("the server runs release " + std::to_string(release.sequence) + " and this client names no content origin (streaming.client.origin, --content-origin)");
        return;
    }
    if (state_.load() == ContentState::Failed && !news) return;  // poll retries on its timer
    start_fetch(release.sequence);
}

bool ClientContent::apply_newest(std::string& error) {
    if (options_.origin.empty()) { error = "this client names no content origin"; return false; }
    if (fetch_) { error = "a fetch of release " + std::to_string(fetch_->want) + " is in flight"; return false; }
    start_fetch(0);
    return true;
}

bool ClientContent::poll() {
    if (!fetch_) {
        const bool behind = wanted_.sequence > running_.sequence && !options_.origin.empty();
        if (behind && state_.load() == ContentState::Failed && platform::monotonic_ns() >= next_retry_) {
            ++counters_.retries;
            start_fetch(wanted_.sequence);
        }
        return false;
    }
    Fetch& f = *fetch_;
    if (!f.decided && f.ready.load(std::memory_order_acquire)) return activate_staged();
    if (!f.done.load(std::memory_order_acquire)) return false;
    platform::join_thread(f.thread);
    f.started = false;
    if (f.decided && f.activated) {
        fetch_.reset();
        if (state_.load() != ContentState::Failed && wanted_.sequence > running_.sequence && !options_.origin.empty()) start_fetch(wanted_.sequence);
        return false;
    }
    counters_.fetch_ns = f.ns;
    if (f.cancel.load()) {
        fetch_.reset();
        state_.store(ContentState::Current);
        if (wanted_.sequence > running_.sequence && !options_.origin.empty()) start_fetch(wanted_.sequence);
        return false;
    }
    if (!f.ok) {
        const std::uint64_t want = f.want;
        const std::string why = f.error;
        fetch_.reset();
        fail("release " + (want != 0 ? std::to_string(want) : std::string("newest")) + " not taken: " + why);
        return false;
    }
    counters_.fetched_bytes += f.bytes;
    fetch_.reset();
    state_.store(ContentState::Current);
    return false;
}

// The frame thread, no file call: the staged release mounted, the running table switched, the world's version and index taken over.
bool ClientContent::activate_staged() {
    JAGE_PROFILE_ZONE("persist.client.apply", "persist");
    Fetch& f = *fetch_;
    f.decided = true;
    const std::int64_t t0 = platform::monotonic_ns();
    {
        const std::lock_guard lock(f.mutex);
        if (!f.cancel.load()) {
            updater_->activate(std::move(f.staged));
            running_.sequence = updater_->sequence();
            std::memcpy(running_.world, f.world.bytes.data(), 32);
            next_index_ = std::move(f.index);
            next_database_.swap(f.database);
            last_changed_.swap(f.changed);
            counters_.fetched_bytes += f.bytes;
            counters_.fetch_ns = f.ns;
            f.activated = true;
        }
    }
    f.wake.notify_one();
    if (!f.activated) return false;
    counters_.apply_ns_max = std::max(counters_.apply_ns_max, platform::monotonic_ns() - t0);
    ++counters_.applied;
    error_.clear();
    state_.store(ContentState::Current);
    core::emit(core::Severity::Info, "persist", f.note);
    return true;
}

Value ClientContent::status() const {
    return Value(Object{{"state", Value(std::string(content_state_name(state_.load())))}, {"build", Value(updater_->build())}, {"sequence", Value(running_.sequence)},
                        {"world", Value(hex_of(running_.world))}, {"zone_sequence", Value(wanted_.sequence)}, {"zone_world", Value(hex_of(wanted_.world))}, {"error", Value(error_)},
                        {"fetches", Value(counters_.fetches)}, {"applied", Value(counters_.applied)}, {"failed", Value(counters_.failed)}, {"fetched_bytes", Value(counters_.fetched_bytes)},
                        {"fetch_ms", Value(static_cast<double>(counters_.fetch_ns) / 1e6)}, {"apply_ms_max", Value(static_cast<double>(counters_.apply_ns_max) / 1e6)},
                        {"resumed", Value(counters_.resumed.applied ? counters_.resumed.sequence : 0)}, {"refetched", Value(static_cast<std::uint64_t>(counters_.resumed.refetched))},
                        {"retries", Value(counters_.retries)}, {"chunks", chunk_sequences()}});
}

Value ClientContent::chunk_sequences() const {
    Object out;
    if (options_.world.empty()) return Value(std::move(out));
    streaming::WorldIndex index;
    std::string error;
    if (!streaming::WorldIndex::read(world_index_path(options_.content_root, options_.world), index, error)) return Value(std::move(out));
    const std::string_view target = index.has_target(streaming::PackageTarget::Client) ? "client" : "server";
    for (std::uint32_t u = 0; u < index.unit_count(); ++u)
        if (const std::uint64_t at = updater_->since(package_path(options_.world, target, index.unit_name(u))); at != 0) out.emplace_back(index.unit_name(u), Value(at));
    return Value(std::move(out));
}

std::string package_path(std::string_view world, std::string_view target, std::string_view unit) {
    return "streaming/" + std::string(world) + "/" + std::string(target) + "/" + std::string(unit) + ".jagechunk";
}

namespace {
std::atomic<ClientContent*> g_active{nullptr};
}  // namespace

ClientContent* active_client_content() noexcept { return g_active.load(); }
void set_active_client_content(ClientContent* content) noexcept { g_active.store(content); }

bool ClientContent::busy() const noexcept { return fetch_ != nullptr; }

void answer_releases(replication::ClientReplication& client, ClientContent& content, ContentRelease& answered) {
    bool announced = false;
    for (const replication::ReceivedEvent& e : client.received()) {
        if (e.earlier_connection || e.type != schema::type_hash_of<ZoneRelease>() || e.value.size() < sizeof(ZoneRelease)) continue;
        ZoneRelease z;
        std::memcpy(&z, e.value.data(), sizeof z);
        ContentRelease r;
        r.sequence = z.sequence;
        std::memcpy(r.world, z.world, 32);
        content.announce(r);
        announced = true;
    }
    // answered at every announcement (a new connection, a server that restarted) and once a fetch made the client current
    const ContentRelease run = content.running();
    if (!announced && same(run, answered)) return;
    if (!announced && !same(run, content.wanted())) return;
    ClientRelease c;
    c.sequence = run.sequence;
    std::memcpy(c.world, run.world, 32);
    if (client.send(c)) answered = run;
}

namespace {

struct ReleaseFollow {
    replication::Session* session = nullptr;
    ClientContent* content = nullptr;
    ContentRelease answered{};
};

}  // namespace

void follow_releases(replication::Session& client, ClientContent& content) {
    auto f = std::make_shared<ReleaseFollow>();
    f->session = &client;
    f->content = &content;
    sim::System d = sim::declared("persist.client.release");
    d.main = [](ecs::World&, const sim::Tick&, void* user) {
        auto* r = static_cast<ReleaseFollow*>(user);
        if (replication::ClientReplication* c = r->session->client()) answer_releases(*c, *r->content, r->answered);
    };
    d.user = f.get();
    (void)client.simulation().add(d);
    client.attach(std::move(f));
}

}  // namespace jage::persist

using ZoneRelease = jage::persist::ZoneRelease;
using ClientRelease = jage::persist::ClientRelease;

JAGE_EVENT_IMPL(ZoneRelease, 1) {
    b.route(jage::schema::EventRoute::ServerToClients);
    b.doc("the server's content release: its sequence and world version, at admission and after each patch");
    JAGE_FIELD(sequence);
    JAGE_FIELD(world);
}
JAGE_EVENT_IMPL(ClientRelease, 1) {
    b.route(jage::schema::EventRoute::ClientToServer);
    b.admission();  // the release gate reads it before it admits
    b.doc("the client's content release once it runs the server's: the server admits it then");
    JAGE_FIELD(sequence);
    JAGE_FIELD(world);
}
JAGE_SYSTEM("persist.client.release", "persist") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN + 5).doc("client: the server's content release followed, the client's release sent back once it runs it");
}
