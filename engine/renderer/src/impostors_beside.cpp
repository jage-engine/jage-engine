// source: own, manual 15 "Impostors"

// Impostors made beside the frames: the cache asked on one thread, bakes and captures on another, uploads in steps (manual 15).
#include "jage/renderer/impostors_beside.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "loader_threads.hpp"
#include "made_texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/load_room.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
namespace {

constexpr std::size_t kLookBatch = 16;      // asked of the cache in one go: the first are shown while the next are read
constexpr std::uint32_t kGroupSteps = 15;   // upload steps the ready ones wait for the rest: each bind compares every instance again
constexpr double kPausePerView = 3;         // of a view's GPU time: a capture leaves three quarters of the device to the frames

std::atomic<bool> g_hold{false}, g_hold_ending{false};

// What a person cancelled, by derivation: no view of this process begins it again until its sources change.
constexpr std::string_view kCancelled = "a person cancelled it; Bake Impostors or a change of its sources makes it";
struct Cancelled {
    std::mutex mutex;
    std::set<std::string> derivations;
    void add(const core::Sha256& d) { const std::lock_guard lock(mutex); derivations.insert(d.hex()); }
    bool has(const core::Sha256& d) { const std::lock_guard lock(mutex); return !derivations.empty() && derivations.contains(d.hex()); }
};
Cancelled& cancelled() { static auto* c = new Cancelled(); return *c; }

// Closed ones whose threads still end; the last reference goes outside the mutex.
struct Closing {
    std::mutex mutex;
    std::vector<std::shared_ptr<ImpostorsBeside>> all;
};
Closing& closing() { static auto* c = new Closing(); return *c; }

std::string store_key(const core::Sha256& derivation) { return "impostor/" + derivation.hex(); }
std::string store_key(const ProjectImpostor& pi) { return store_key(pi.texture_derivation); }

std::uint64_t array_bytes(const assets::ImpostorTextures& t, std::uint32_t array) {
    const auto of = [](const assets::TextureBlob& b) { std::uint64_t n = 0; for (const auto& mip : b.mips) n += mip.bytes.size(); return n; };
    return array == 0 ? of(t.albedo) + of(t.emission) : of(array == 1 ? t.normal : array == 2 ? t.surface : t.depth);
}

}  // namespace

struct ImpostorsBeside::Impl {
    enum class Hand : std::uint8_t { None, Asking, Making, Uploading };
    // Its texture arrays as a loader thread makes them.
    struct Loaded {
        std::array<MadeTexture, Renderer::kImpostorArrays> arrays;
        std::atomic<bool> ended{false};
        [[nodiscard]] bool on_its_way() const {
            return !ended.load(std::memory_order_acquire) || std::ranges::any_of(arrays, [](const MadeTexture& t) { return t.valid() && !t.ticket().ended(); });
        }
        [[nodiscard]] bool whole(const TextureStore& store) const {
            return std::ranges::all_of(arrays, [&store](const MadeTexture& t) { return t.valid() && t.ticket().state() == UploadState::Done && store.takes(t.texture()); });
        }
    };
    struct Entry {
        ImpostorRequest request;
        Renderer::AssetOwner owner = Renderer::AssetOwner::Caller;
        std::set<std::string, std::less<>> documents;  // that ask for it
        bool unnamed = false;                   // a document without a name asks for it: nobody hears when that ends
        Hand hand = Hand::None;                 // Making or Uploading
        bool asking = false;                    // the cache is asked, also beside a capture whose sources may have changed
        bool look = true;                       // to be asked of the cache
        bool cold = false;                      // to be made
        bool stale = false;                     // what is made now is of sources that are no longer the project's
        bool again = false;                     // wanted since it was idle: asked for anew if it went meanwhile
        bool refused = false;
        bool retried = false;                   // after a failed device, once
        core::Sha256 lacks, making;             // the derivation the cache lacks, and the one made now
        std::shared_ptr<ProjectImpostor> made;  // to be uploaded
        std::shared_ptr<Loaded> loaded;         // of it; none where the upload step takes the texels
        std::uint32_t arrays = 0;               // of it uploaded by that step
        std::string store;                      // the store key it draws with, empty while its meshes draw
        [[nodiscard]] bool wanted() const { return unnamed || !documents.empty(); }
    };

    Renderer& renderer;
    LoaderThreads& loaders;                  // the renderer's, asked nothing once stopped
    std::shared_ptr<const platform::ResolvedRoot> root;
    mutable std::mutex mutex;
    mutable std::mutex question;             // held while the room and its device are asked; never taken under `mutex`
    std::condition_variable wake;
    std::map<std::uint64_t, Entry> entries;  // by impostor key
    std::shared_ptr<assets::Database> db;    // null: opened by the thread that needs it next
    std::set<std::string> told;              // the reasons already said
    std::uint32_t grouped = 0;               // upload steps since the first of the ready ones
    std::uint64_t bound = 0, captured = 0, baked = 0, stopped = 0;
    const bool capture;                      // whether the renderer's device allows captures
    std::atomic<bool> stop{false};
    std::atomic<std::uint32_t> running{0};   // threads whose function has not returned
    std::atomic<std::uint64_t> steps{0};
    platform::ThreadHandle asker, maker;
    bool failed = false;                     // a thread did not start

    Impl(Renderer& r, std::shared_ptr<const platform::ResolvedRoot> project) : renderer(r), loaders(r.loader_threads()), root(std::move(project)), capture(may_capture(r)) {}
    void end() {
        std::vector<std::shared_ptr<Loaded>> back;  // to the store, which may go next
        {
            const std::lock_guard lock(mutex);
            stop.store(true);
            for (auto& [key, e] : entries) if (e.loaded != nullptr) back.push_back(std::move(e.loaded));
        }
        wake.notify_all();
        { const std::lock_guard asked(question); }  // one on its way ends first: the renderer and its device may go now
    }
    ~Impl() {
        end();
        if (asker.joinable) platform::join_thread(asker);
        if (maker.joinable) platform::join_thread(maker);
    }

    // Under the mutex: the thread `main` runs from now on, started once.
    void run(platform::ThreadHandle& thread, void (*main)(void*)) {
        if (thread.joinable || failed || stop.load()) return;
        running.fetch_add(1);
        if (platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, main, this, thread)) return;
        running.fetch_sub(1);
        failed = true;
        core::emit(core::Severity::Warning, "renderer", "a thread for impostors did not start: their meshes keep drawing");
    }

    // Under the mutex; closed, the renderer may be gone.
    [[nodiscard]] bool mesh_bound(const Entry& e) const { return !stop.load() && renderer.asset_bound_now(e.request.renderer.mesh.id); }

    std::shared_ptr<assets::Database> database() {
        {
            const std::lock_guard lock(mutex);
            if (db != nullptr) return db;
        }
        auto fresh = std::make_shared<assets::Database>(root);
        if (!fresh->open()) return nullptr;
        const std::lock_guard lock(mutex);
        if (db == nullptr) db = std::move(fresh);
        return db;
    }

    // Asked outside the mutex, which a frame takes. Closed, the renderer may be gone.
    [[nodiscard]] std::uint64_t free_bytes() const {
        constexpr std::uint64_t unbounded = std::numeric_limits<std::uint64_t>::max();
        const std::lock_guard lock(question);
        return stop.load() ? unbounded : loaders.room()->free().value_or(unbounded);
    }

    // Under the mutex: what `hand` may work on next, taken while as much as waits for its upload stays free; one alone always goes.
    void take(Hand hand, std::size_t most, std::uint64_t free, std::vector<ImpostorRequest>& out) {
        const bool ask = hand == Hand::Asking;
        std::uint64_t held = 0;
        for (const auto& [key, e] : entries) if (e.made != nullptr) held += assets::impostor_texture_bytes(e.made->textures);
        for (auto& [key, e] : entries) {
            if (out.size() >= most || (held != 0 && held >= free)) return;
            if (e.asking || e.made != nullptr || !e.wanted() || !mesh_bound(e)) continue;
            if (ask ? !e.look || e.hand == Hand::Uploading : !e.cold || e.look || e.hand != Hand::None) continue;
            if (ask) { e.look = false; e.asking = true; }
            else { e.hand = Hand::Making; e.making = e.lacks; e.cold = e.refused = false; }
            const std::uint64_t side = std::uint64_t{e.request.settings.frames} * e.request.settings.frame_size;
            held += side * side * 4;  // at most what its atlases take
            out.push_back(e.request);
        }
    }

    // What the asker took comes back: found, missing in the cache, or refused. A capture that runs meanwhile goes on while its sources stand.
    void answered(const std::vector<ImpostorRequest>& taken, std::vector<ProjectImpostor>& made, const std::vector<ImpostorCold>& cold, const std::vector<ImpostorFailure>& failures, std::vector<std::string>& lines) {
        for (const ImpostorRequest& r : taken) entries.at(r.key).asking = false;
        // one that was made meanwhile is uploaded first and asked for again
        const auto waits = [](Entry& e) { e.look = e.look || e.made != nullptr; return e.made != nullptr; };
        for (ProjectImpostor& pi : made) {
            Entry& e = entries.at(pi.key);
            if (waits(e)) continue;
            e.stale = e.hand == Hand::Making;
            e.cold = e.refused = false;
            if (store_key(pi) != e.store) keep(e, std::move(pi));
        }
        for (const ImpostorCold& c : cold) {
            Entry& e = entries.at(c.key);
            if (waits(e) || (e.hand == Hand::Making && !e.stale && c.packed == e.making)) continue;
            e.stale = e.hand == Hand::Making;
            e.refused = false;
            if (cancelled().has(c.packed)) { e.cold = false; e.refused = !e.look && mesh_bound(e); continue; }  // said when it was cancelled
            e.cold = store_key(c.packed) != e.store;  // drawn already: the cache could not keep it
            e.lacks = c.packed;
        }
        for (const ImpostorFailure& f : failures) {
            Entry& e = entries.at(f.key);
            if (waits(e)) continue;
            e.stale = e.hand == Hand::Making;
            e.cold = false;
            refuse(e, f, lines);
        }
    }

    // What the maker took comes back; of a stale one the asker's answer stands.
    void finished(const std::vector<ImpostorRequest>& taken, std::vector<ProjectImpostor>& made, const std::vector<ImpostorFailure>& failures, std::vector<std::string>& lines) {
        std::set<std::uint64_t> stale;
        for (const ImpostorRequest& r : taken) {
            Entry& e = entries.at(r.key);
            e.hand = Hand::None;
            if (std::exchange(e.stale, false)) stale.insert(r.key);
        }
        stopped += stale.size();
        for (ProjectImpostor& pi : made) {
            if (stale.contains(pi.key)) continue;
            Entry& e = entries.at(pi.key);
            e.retried = false;
            if (store_key(pi) != e.store) keep(e, std::move(pi));
        }
        for (const ImpostorFailure& f : failures) {
            if (stale.contains(f.key)) continue;
            Entry& e = entries.at(f.key);
            if (f.cause == ImpostorFailure::Cause::Cancelled) { cancelled().add(e.making); refuse(e, said(e, kCancelled), lines); }
            else if (f.cause == ImpostorFailure::Cause::Stopped) { ++stopped; e.look = e.wanted() && mesh_bound(e); }
            else if (f.cause == ImpostorFailure::Cause::Device && !std::exchange(e.retried, true)) e.cold = true;
            else refuse(e, f, lines);
        }
    }

    void keep(Entry& e, ProjectImpostor&& pi) {
        captured += pi.captured ? 1 : 0;
        baked += pi.baked ? 1 : 0;
        e.arrays = 0;
        e.made = std::make_shared<ProjectImpostor>(std::move(pi));
        e.made->blob = assets::impostor_blob_from_header(assets::impostor_header(e.made->blob));  // the upload takes the encoded atlases
        load(e);
    }

    void load(Entry& e) {
        e.loaded.reset();
        if (stop.load() || loaders.uploads() == nullptr) return;
        e.loaded = std::make_shared<Loaded>();
        loaders.run(e.loaded.get(), [&store = std::as_const(renderer.textures()), to = e.loaded, pi = e.made](LoadUploads::Batch* batch, LoadUploads::Wait wait) {
            std::vector<assets::TextureBlob> pair;
            for (std::uint32_t k = 0; k < Renderer::kImpostorArrays; ++k) {
                TextureStore::TextureLevels from;
                if (!store.levels_of(Renderer::impostor_layers(pi->blob, pi->textures, k, pair), store.mip_limit(), from, TextureStore::LayerMeans::Unread)) break;
                to->arrays[k] = MadeTexture(store, store.load(*batch, from, wait));
                if (!to->arrays[k].valid()) break;
            }
            to->ended.store(true, std::memory_order_release);
        });
    }

    static ImpostorFailure said(const Entry& e, std::string_view why) { return ImpostorFailure{e.request.name, e.request.key, e.request.mesh, e.request.material, std::string(why), 1 + e.request.repeats.size()}; }

    void refuse(Entry& e, const ImpostorFailure& f, std::vector<std::string>& lines) {
        if (e.look || stop.load() || !mesh_bound(e)) return;  // a newer state of its sources is asked for, or nobody draws it
        e.refused = true;
        if (told.insert(f.reason).second) lines.push_back(f.entity + (f.entities > 1 ? " and " + std::to_string(f.entities - 1) + " more" : "") + ": no impostor, " + f.reason);
    }

    void derive(Hand hand, const std::vector<ImpostorRequest>& taken, ImpostorDerivation& how) {
        std::vector<ProjectImpostor> made;
        std::vector<ImpostorCold> cold;
        std::vector<ImpostorFailure> failures;
        if (const std::shared_ptr<assets::Database> source = database(); source != nullptr) {
            how.cold = &cold;
            how.failures = &failures;
            std::string profile = built_texture_profile(*source), error;
            if (profile.empty()) profile = shaders::default_profile();
            (void)derive_impostors(*source, taken, profile, made, error, how);
        } else {
            for (const ImpostorRequest& r : taken) failures.push_back(ImpostorFailure{r.name, r.key, r.mesh, r.material, "the project's asset database did not open", 1 + r.repeats.size()});
        }
        std::vector<std::string> lines;
        {
            const std::lock_guard lock(mutex);
            if (hand == Hand::Asking) answered(taken, made, cold, failures, lines); else finished(taken, made, failures, lines);
            if (!cold.empty()) run(maker, &make_main);
        }
        wake.notify_all();
        if (!made.empty()) platform::wake_events();  // an editor without events sleeps
        for (const std::string& line : lines) core::emit(core::Severity::Warning, "renderer", line);
    }

    struct Running { Impl& m; ~Running() { m.running.fetch_sub(1); } };

    static void ask_main(void* arg) {
        Impl& m = *static_cast<Impl*>(arg);
        const Running until_the_end{m};
        platform::set_current_thread_name("jage-impostors");
        for (;;) {
            std::vector<ImpostorRequest> taken;
            while (taken.empty()) {
                const std::uint64_t free = m.free_bytes();
                std::unique_lock lock(m.mutex);
                if (m.stop.load()) return;
                m.take(Hand::Asking, kLookBatch, free, taken);
                if (taken.empty()) m.wake.wait(lock);
            }
            JAGE_PROFILE_ZONE("impostors.ask", "renderer");
            ImpostorDerivation how;
            how.warm_only = true;
            m.derive(Hand::Asking, taken, how);
        }
    }

    // Between two views or steps: the frames' share of the device, a test's hold, and whether anybody still wants the impostor.
    bool go_on(std::uint64_t key, double view_ms) {
        steps.fetch_add(1, std::memory_order_relaxed);
        const std::int64_t until = platform::monotonic_ns() + static_cast<std::int64_t>(view_ms * kPausePerView * 1e6);
        for (;;) {
            if (stop.load() && !g_hold_ending.load()) return false;
            if (!stop.load()) {
                const std::lock_guard lock(mutex);
                const Entry& e = entries.at(key);
                if (e.stale || !e.wanted() || !mesh_bound(e) || cancelled().has(e.making)) return false;
            }
            const std::int64_t left = until - platform::monotonic_ns();
            if (left <= 0 && !g_hold.load(std::memory_order_relaxed)) return true;
            platform::sleep_ns(std::clamp<std::int64_t>(left, 1'000'000, 10'000'000));
        }
    }

    static void make_main(void* arg) {
        Impl& m = *static_cast<Impl*>(arg);
        const Running until_the_end{m};
        platform::set_current_thread_name("jage-impostor-bake");
        (void)platform::set_current_thread_priority(platform::ThreadPriority::Low);
        const rhi::UncountedCompiles uncounted;  // a capture's pipelines are none of the game's
        ImpostorCaptureDevice device;
        for (;;) {
            std::vector<ImpostorRequest> taken;
            for (bool open = true; taken.empty();) {
                const std::uint64_t free = m.free_bytes();
                std::unique_lock lock(m.mutex);
                if (m.stop.load()) return;
                m.take(Hand::Making, 1, free, taken);
                if (!taken.empty()) break;
                if (!open) { m.wake.wait(lock); continue; }
                lock.unlock();
                device.close();  // nothing left to capture
                open = false;
            }
            JAGE_PROFILE_ZONE("impostors.make", "renderer");
            const std::uint64_t key = taken.front().key;
            ImpostorDerivation how;
            how.capture = m.capture;
            how.device = &device;
            how.pace.go_on = [&m, key](double ms) { return m.go_on(key, ms); };
            how.pace.cpu = [](const std::function<void()>& work) {
                jobs::Counter done;
                jobs::JobDesc job;
                job.name = "impostor.bake";
                job.subsystem = "renderer";
                job.signal = &done;
                job.background = true;
                job.fn = work;
                jobs::run(std::move(job));
                jobs::wait(done);
            };
            m.derive(Hand::Making, taken, how);
        }
    }
};

ImpostorsBeside::ImpostorsBeside(Renderer& renderer, const scene::Project& project) : impl_(std::make_unique<Impl>(renderer, project.resolved_root())) {}
ImpostorsBeside::~ImpostorsBeside() = default;
void ImpostorsBeside::close() {
    impl_->end();
    Closing& c = closing();
    std::vector<std::shared_ptr<ImpostorsBeside>> ended;
    const std::lock_guard lock(c.mutex);
    for (auto& b : c.all) if (b->closed()) ended.push_back(std::move(b));
    std::erase(c.all, nullptr);
    if (!closed()) c.all.push_back(shared_from_this());
}
bool ImpostorsBeside::closed() const noexcept { return impl_->stop.load() && impl_->running.load() == 0; }
void ImpostorsBeside::finish_closed() {
    std::vector<std::shared_ptr<ImpostorsBeside>> all;
    { const std::lock_guard lock(closing().mutex); all.swap(closing().all); }
}

std::vector<std::shared_ptr<ImpostorsBeside>> ImpostorsBeside::take_closed() {
    std::vector<std::shared_ptr<ImpostorsBeside>> ended;
    Closing& c = closing();
    const std::lock_guard lock(c.mutex);
    for (auto& b : c.all) if (b->closed()) ended.push_back(std::move(b));
    std::erase(c.all, nullptr);
    return ended;
}
bool ImpostorsBeside::threads_run() {
    Closing& c = closing();
    const std::lock_guard lock(c.mutex);
    return std::ranges::any_of(c.all, [](const auto& b) { return !b->closed(); });
}

void ImpostorsBeside::hold(bool on, bool ending) noexcept { g_hold.store(on); g_hold_ending.store(on && ending); }

void ImpostorsBeside::want(std::vector<ImpostorRequest>&& requests, Renderer::AssetOwner owner, std::string_view document) {
    Impl& m = *impl_;
    {
        const std::lock_guard lock(m.mutex);
        if (!document.empty()) for (auto& [key, e] : m.entries) if (const auto named = e.documents.find(document); named != e.documents.end()) e.documents.erase(named);
        if (requests.empty()) return;
        for (ImpostorRequest& r : requests) {
            const auto [it, first] = m.entries.try_emplace(r.key);
            Impl::Entry& e = it->second;
            e.again = true;
            if (document.empty()) e.unnamed = true; else e.documents.emplace(document);
            // what draws, waits for its upload or was refused is looked at again when its sources change, not with every bind
            if (!first && !(e.request.settings == r.settings)) e.look = true;
            e.owner = owner;
            e.request = std::move(r);
        }
        m.run(m.asker, &Impl::ask_main);
    }
    m.wake.notify_all();
}

void ImpostorsBeside::source(std::shared_ptr<assets::Database> db) {
    Impl& m = *impl_;
    std::shared_ptr<assets::Database> old;
    {
        const std::lock_guard lock(m.mutex);
        old = std::exchange(m.db, std::move(db));
        for (auto& [key, e] : m.entries) { e.look = true; e.retried = false; }
        m.told.clear();
    }
    m.wake.notify_all();
}

void ImpostorsBeside::upload(std::int64_t until_ns, std::uint64_t& spent) {
    Impl& m = *impl_;
    // a map's nodes stay where they are, and only this step erases them
    struct Item { Impl::Entry* entry; std::uint64_t mesh; Renderer::AssetOwner owner; std::string store, before; bool ended = false, bound = false, loaded = false; };
    TextureStore& textures = m.renderer.textures();
    std::vector<Item> ready;
    bool more = false;  // others the group waits for
    {
        const std::lock_guard lock(m.mutex);
        if (m.entries.empty()) return;
        bool asked = false;
        for (auto it = m.entries.begin(); it != m.entries.end();) {
            Impl::Entry& e = it->second;
            if (!e.store.empty() && !m.renderer.impostor_bound(it->first)) e.store.clear();  // it went with its mesh
            const bool idle = e.hand == Impl::Hand::None && !e.asking && e.made == nullptr;
            if (idle && e.store.empty()) {
                const bool nothing = !e.look && !e.cold && !e.refused;
                if (!e.wanted() || (nothing && !e.again)) { it = m.entries.erase(it); continue; }
                e.look = e.look || nothing;
            }
            if (idle || !e.store.empty()) e.again = false;
            asked = asked || (e.look && !e.asking) || (e.cold && idle);
            if (e.made != nullptr && e.hand == Impl::Hand::None && e.loaded != nullptr && e.loaded->on_its_way()) more = true;
            else if (e.made != nullptr && e.hand == Impl::Hand::None) { e.hand = Impl::Hand::Uploading; ready.push_back(Item{&e, e.made->renderer.mesh.id, e.owner, store_key(*e.made), e.store}); }
            else if (e.store.empty() && (e.look || e.asking) && e.hand != Impl::Hand::Making && m.mesh_bound(e)) more = true;
            ++it;
        }
        if (asked) m.wake.notify_all();  // a mesh may be bound by now
    }
    if (ready.empty()) return;
    JAGE_PROFILE_ZONE("impostors.upload", "renderer");
    const auto failed = [](const Item& i) { core::emit(core::Severity::Warning, "renderer", i.entry->made->name + ": the impostor did not upload"); };
    std::vector<Item*> whole;
    for (Item& i : ready) {
        Impl::Entry& e = *i.entry;
        if (!m.renderer.asset_bound_now(i.mesh)) { e.arrays = 0; i.ended = true; continue; }
        i.loaded = e.loaded != nullptr && e.loaded->whole(textures);
        bool ok = true;
        while (ok && !i.loaded && e.arrays < Renderer::kImpostorArrays) {
            const std::uint64_t bytes = array_bytes(e.made->textures, e.arrays);
            if (spent != 0 && platform::monotonic_ns() >= until_ns) break;
            ok = m.renderer.add_impostor_array(i.store, e.made->blob, e.made->textures, e.arrays);
            spent += bytes;
            e.arrays += ok ? 1 : 0;
        }
        if (!ok) { failed(i); e.arrays = 0; i.ended = true; }
        else if (i.loaded || e.arrays == Renderer::kImpostorArrays) whole.push_back(&i);
        else more = true;
    }
    if (!whole.empty() && more && until_ns != std::numeric_limits<std::int64_t>::max() && ++m.grouped < kGroupSteps) whole.clear();
    if (!whole.empty()) m.grouped = 0;
    for (Item* i : whole) {
        const ProjectImpostor& pi = *i->entry->made;
        i->ended = true;
        if (i->loaded) for (std::uint32_t k = 0; k < Renderer::kImpostorArrays; ++k) {
            MadeTexture& t = i->entry->loaded->arrays[k];
            m.loaders.uploads()->order_frame(t.ticket());
            textures.offer(Renderer::impostor_array_key(i->store, k), t.take());
        }
        const std::uint32_t material = m.renderer.add_impostor(i->store, pi.blob, pi.textures, &pi.source);
        textures.withdraw_offers();
        if (material == 0xFFFFFFFFu) { failed(*i); continue; }
        i->bound = true;
        m.renderer.bind_impostor(pi.key, material);
        m.renderer.own_impostor(i->mesh, pi.key, i->store, i->owner);
        if (!i->before.empty()) m.renderer.free_impostor(i->before);
    }
    if (!whole.empty()) textures.end_hand_over();
    for (const Item& i : ready) if (i.ended && !i.bound) m.renderer.free_impostor(i.store);
    {
        const std::lock_guard lock(m.mutex);
        for (Item& i : ready) {
            Impl::Entry& e = *i.entry;
            e.hand = Impl::Hand::None;
            if (!i.ended) continue;
            e.made.reset();
            e.loaded.reset();
            e.refused = !i.bound && m.mesh_bound(e);
            if (!i.bound) continue;
            e.store = std::move(i.store);
            ++m.bound;
        }
    }
    m.wake.notify_all();
}

ImpostorWork ImpostorsBeside::work() const {
    const Impl& m = *impl_;
    ImpostorWork w;
    w.steps = m.steps.load(std::memory_order_relaxed);
    const std::lock_guard lock(m.mutex);
    const bool makes = !m.failed || m.maker.joinable;
    for (const auto& [key, e] : m.entries) {
        const bool made = e.made != nullptr;
        if (!made && !e.wanted()) continue;
        w.left += (e.cold && makes && m.mesh_bound(e)) || e.hand == Impl::Hand::Making ? 1 : 0;  // nobody makes one whose mesh went
        w.refused += e.refused ? 1 : 0;
        if (made || (e.store.empty() && (e.look || e.asking) && e.hand != Impl::Hand::Making && m.mesh_bound(e))) ++w.loading;
    }
    if (m.failed) w.loading = 0;  // nobody ends them
    w.bound = m.bound;
    w.captured = m.captured;
    w.baked = m.baked;
    w.stopped = m.stopped;
    return w;
}

}  // namespace jage::renderer
