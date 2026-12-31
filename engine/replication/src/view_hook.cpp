// The session view's side in replication: the viewer factory the render twin registers, the per-tick world hash and the second meter.
#include "jage/replication/view.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"

namespace jage::replication {
namespace {

std::atomic<ViewerFactory> g_factory{nullptr};

constexpr std::uint64_t kFnvOffset = 0xcbf29ce484222325ull, kFnvPrime = 0x100000001b3ull;
void mix(std::uint64_t& h, const void* data, std::size_t size) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i) h = (h ^ p[i]) * kFnvPrime;
}
void mix_place(std::uint64_t& h, std::int32_t id, const scene::WorldPosition& at) noexcept {
    mix(h, &id, sizeof id);
    mix(h, &at.ecef, sizeof at.ecef);
    mix(h, &at.rotation, sizeof at.rotation);
}
void mix_pose(std::uint64_t& h, std::int32_t id, const scene::Transform& t) noexcept {
    mix(h, &id, sizeof id);
    mix(h, &t.position, sizeof t.position);
    mix(h, &t.rotation, sizeof t.rotation);
}

}  // namespace

bool view_camera_from(std::string_view name, ViewCamera& out) noexcept {
    if (name == "orbit") out = ViewCamera::Orbit;
    else if (name == "top") out = ViewCamera::Top;
    else if (name == "follow") out = ViewCamera::Follow;
    else return false;
    return true;
}

void set_viewer_factory(ViewerFactory factory) noexcept { g_factory.store(factory); }

std::unique_ptr<SessionViewer> make_viewer(const ViewOptions& options, std::string& error) {
    const ViewerFactory f = g_factory.load();
    if (f == nullptr) {
        error = "this build has no renderer: the server profile runs sessions without a view";
        return nullptr;
    }
    return f(options, error);
}

struct WorldHasher::Impl {
    LocalHost& host;
    std::unique_ptr<ecs::Query> server;
    std::vector<std::unique_ptr<ecs::Query>> clients;
    explicit Impl(LocalHost& h) : host(h) {}
};

WorldHasher::WorldHasher(LocalHost& host) : impl_(std::make_unique<Impl>(host)) {
    impl_->server = std::make_unique<ecs::Query>(host.server().world(), ecs::QueryDesc{{ecs::type_id<NetGhost>(), ecs::type_id<scene::Transform>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    for (std::size_t i = 0; i < host.client_count(); ++i)
        impl_->clients.push_back(std::make_unique<ecs::Query>(host.client(i).world(), ecs::QueryDesc{{ecs::type_id<NetGhost>(), ecs::type_id<NetPredicted>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false}));
}

WorldHasher::~WorldHasher() = default;

std::uint64_t WorldHasher::hash() {
    std::uint64_t h = kFnvOffset;
    impl_->server->each_chunk([&](ecs::ChunkView& v) {
        const auto ghosts = v.get_read<NetGhost>();
        const auto poses = v.get_read<scene::Transform>();
        const auto places = v.get_read<scene::WorldPosition>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (places.data() == nullptr) mix_pose(h, ghosts[i].id, poses[i]);
            else mix_place(h, ghosts[i].id, places[i]);
        }
    });
    for (std::size_t c = 0; c < impl_->clients.size() && c < impl_->host.client_count(); ++c) {
        ClientReplication* client = impl_->host.client(c).client();
        if (client == nullptr) continue;
        impl_->clients[c]->each_chunk([&](ecs::ChunkView& v) {
            const auto ghosts = v.get_read<NetGhost>();
            const auto poses = v.get_read<scene::Transform>();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                scene::Transform simulated = poses[i];
                (void)client->simulated_pose(v.entities()[i], simulated);
                mix_pose(h, ghosts[i].id, simulated);
            }
        });
        const ClientStats& st = client->stats();
        const std::uint64_t counters[3] = {st.corrections, st.resimulated_ticks, st.snapshots};
        mix(h, counters, sizeof counters);
    }
    return h;
}

bool SecondMeter::tick(LocalHost& host, std::uint32_t hz, ViewTick& t) {
    ServerReplication* server = host.server().server();
    if (server == nullptr || hz == 0) return false;
    const ServerStats& st = server->stats();
    std::uint64_t corrections = 0;
    for (std::size_t i = 0; i < host.client_count(); ++i)
        if (const ClientReplication* c = host.client(i).client(); c != nullptr) corrections += c->stats().corrections;
    if (!started_) {
        started_ = true;
        bytes0_ = st.snapshot_bytes;
        corrections0_ = corrections;
        return false;
    }
    ms_sum_ += t.server_ms;
    interest_sum_ += st.interest_mean;
    if (++ticks_ < hz) return false;
    t.second = ++second_;
    t.second_server_ms = ms_sum_ / static_cast<double>(ticks_);
    t.connected = static_cast<std::uint32_t>(st.in_game);
    t.kbps_per_client = st.in_game == 0 ? 0 : static_cast<double>(st.snapshot_bytes - bytes0_) * 8 / 1000 / static_cast<double>(st.in_game);
    t.corrections_per_client = host.client_count() == 0 ? 0 : static_cast<double>(corrections - corrections0_) / static_cast<double>(host.client_count());
    t.interest = interest_sum_ / static_cast<double>(ticks_);
    ticks_ = 0;
    ms_sum_ = interest_sum_ = 0;
    bytes0_ = st.snapshot_bytes;
    corrections0_ = corrections;
    return true;
}

bool write_world_hashes(const std::string& folder, const std::vector<std::vector<std::uint64_t>>& repeats, std::string& error) {
    std::string csv = "repeat,tick,hash\n";
    char line[64];
    for (std::size_t r = 0; r < repeats.size(); ++r)
        for (std::size_t t = 0; t < repeats[r].size(); ++t) {
            std::snprintf(line, sizeof line, "%zu,%zu,%016llx\n", r, t, static_cast<unsigned long long>(repeats[r][t]));
            csv += line;
        }
    (void)platform::create_directories(folder);
    const std::string path = platform::join(folder, "world-hashes.csv");
    if (!platform::write_file(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(csv.data()), csv.size()))) {
        error = "cannot write " + path;
        return false;
    }
    return true;
}

}  // namespace jage::replication
