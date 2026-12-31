// Audio zones: the fold over the zones that hold a point, the listener's fold in the director's frame, reverb slots, ambience.
#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "director.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"

namespace jage::audio {
namespace {

constexpr float kLowpassOffHz = 22000, kHighpassOffHz = 10;
constexpr float kSlotSilence = 1e-4f;  // -80 dB: a released slot's tail below it frees the slot
constexpr std::size_t kMaxFoldBuses = 64;
constexpr double kAmbienceHold = 0.1;  // seconds an ambience stays silent after its weight reached 0

float length3(float x, float y, float z) noexcept { return std::sqrt(x * x + y * y + z * z); }

bool depth_of(const ZoneState& z, Vec3 p, float& depth, ZoneDepthFn fn, void* user) noexcept {
    const float* m = z.world;
    const float dx = p.x - m[12], dy = p.y - m[13], dz = p.z - m[14];
    switch (z.shape) {
        case AudioShape::Box: {
            const float half[3] = {std::fabs(z.size.x) * 0.5f, std::fabs(z.size.y) * 0.5f, std::fabs(z.size.z) * 0.5f};
            float d = 3.4e38f;
            for (int a = 0; a < 3; ++a) {
                const float* axis = m + a * 4;
                const float len = length3(axis[0], axis[1], axis[2]);
                if (!(len > 1e-8f)) { depth = -1; return true; }  // a flat box holds nothing
                const float along = (dx * axis[0] + dy * axis[1] + dz * axis[2]) / len;
                d = std::min(d, half[a] * len - std::fabs(along));
            }
            depth = d;
            return true;
        }
        case AudioShape::Sphere: {
            const float scale = std::max({length3(m[0], m[1], m[2]), length3(m[4], m[5], m[6]), length3(m[8], m[9], m[10])});
            depth = std::fabs(z.radius) * scale - length3(dx, dy, dz);
            return true;
        }
        case AudioShape::Collider:
            return fn != nullptr && fn(user, z.entity, p, depth);
    }
    return false;
}

struct BusRemainder { std::uint64_t bus = 0; float rest = 1; };
float& remainder_of(std::array<BusRemainder, kMaxFoldBuses>& r, std::size_t& n, std::uint64_t bus) noexcept {
    for (std::size_t i = 0; i < n; ++i) if (r[i].bus == bus) return r[i].rest;
    if (n == r.size()) return r[n - 1].rest;
    r[n] = BusRemainder{bus, 1};
    return r[n++].rest;
}

std::string hex_id(std::uint64_t id) {
    char b[24];
    std::snprintf(b, sizeof b, "%016" PRIx64, id);
    return b;
}

}  // namespace

bool zone_weight(const ZoneState& zone, Vec3 point, float& weight, ZoneDepthFn depth, void* depth_user) noexcept {
    float d = 0;
    if (!depth_of(zone, point, d, depth, depth_user)) { weight = 0; return false; }
    if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z)) { weight = 0; return true; }
    if (!std::isfinite(d) || d <= 0) { weight = 0; return true; }
    if (!(zone.blend > 0)) { weight = 1; return true; }
    const float t = std::min(1.0f, d / zone.blend);
    weight = zone.falloff == ZoneFalloff::Linear ? t : t * t * (3 - 2 * t);
    return true;
}

void resolve_zones(std::span<const ZoneState> zones, Vec3 point, ZoneFold& out, ZoneDepthFn depth, void* depth_user) {
    out.clear();
    for (std::uint32_t i = 0; i < zones.size(); ++i) {
        float w = 0;
        if (!zone_weight(zones[i], point, w, depth, depth_user)) { out.skipped.push_back(zones[i].entity); continue; }
        if (!(w > 0)) continue;
        ZoneWeight zw;
        zw.entity = zones[i].entity;
        zw.zone = i;
        zw.weight = w;
        out.zones.push_back(zw);
    }
    // lowest first, so each zone is applied over the ones before it and the top one at full weight wins
    std::sort(out.zones.begin(), out.zones.end(), [&](const ZoneWeight& a, const ZoneWeight& b) {
        const std::int32_t pa = zones[a.zone].priority, pb = zones[b.zone].priority;
        return pa != pb ? pa < pb : a.entity < b.entity;
    });
    // effective weights: a zone's weight times (1 - weight) of every zone above it with the same channel
    float rest_reverb = 1, rest_snapshot = 1, rest_ambience = 1, rest_surfaces = 1;
    std::array<BusRemainder, kMaxFoldBuses> filter_rest{}, volume_rest{};
    std::size_t filter_n = 0, volume_n = 0;
    for (std::size_t k = out.zones.size(); k-- > 0;) {
        ZoneWeight& zw = out.zones[k];
        const ZoneState& z = zones[zw.zone];
        const float w = zw.weight;
        if ((z.behaviours & kZoneReverb) != 0) { zw.reverb = w * rest_reverb; rest_reverb *= 1 - w; }
        if ((z.behaviours & kZoneSnapshot) != 0) { zw.snapshot = w * rest_snapshot; rest_snapshot *= 1 - w; }
        if ((z.behaviours & kZoneAmbience) != 0) { zw.ambience = w * rest_ambience; rest_ambience *= 1 - w; }
        if ((z.behaviours & kZoneSurfaces) != 0) { zw.surfaces = w * rest_surfaces; rest_surfaces *= 1 - w; }
        if ((z.behaviours & kZoneFilter) != 0) { float& r = remainder_of(filter_rest, filter_n, z.filter_bus.hash); zw.filter = w * r; r *= 1 - w; }
        if ((z.behaviours & kZoneBusVolumes) != 0)
            for (std::uint32_t e = 0; e < std::min(z.bus_volume_count, kMaxZoneBusVolumes); ++e) { float& r = remainder_of(volume_rest, volume_n, z.bus_volumes[e].bus.hash); zw.bus_volumes[e] = w * r; r *= 1 - w; }
    }
    out.base = rest_reverb;
    // the states: each zone moves its channel's state towards its own by its weight, cutoffs in log frequency
    for (const ZoneWeight& zw : out.zones) {
        const ZoneState& z = zones[zw.zone];
        const float w = zw.weight;
        if ((z.behaviours & kZoneFilter) != 0) {
            ZoneFilter* f = nullptr;
            for (ZoneFilter& x : out.filters) if (x.bus == z.filter_bus) f = &x;
            if (f == nullptr) { out.filters.push_back(ZoneFilter{z.filter_bus, std::log(kLowpassOffHz), std::log(kHighpassOffHz), 0}); f = &out.filters.back(); }
            const float lp = std::log(z.lowpass_hz > 0 ? std::min(z.lowpass_hz, kLowpassOffHz) : kLowpassOffHz);
            const float hp = std::log(z.highpass_hz > kHighpassOffHz ? z.highpass_hz : kHighpassOffHz);
            f->lowpass_hz += (lp - f->lowpass_hz) * w;
            f->highpass_hz += (hp - f->highpass_hz) * w;
            f->gain_db += ((std::isfinite(z.gain_db) ? z.gain_db : 0.0f) - f->gain_db) * w;
        }
        if ((z.behaviours & kZoneBusVolumes) != 0)
            for (std::uint32_t e = 0; e < std::min(z.bus_volume_count, kMaxZoneBusVolumes); ++e) {
                ZoneBusLevel* l = nullptr;
                for (ZoneBusLevel& x : out.buses) if (x.bus == z.bus_volumes[e].bus) l = &x;
                if (l == nullptr) { out.buses.push_back(ZoneBusLevel{z.bus_volumes[e].bus, 0}); l = &out.buses.back(); }
                const float db = std::isfinite(z.bus_volumes[e].volume_db) ? z.bus_volumes[e].volume_db : 0.0f;
                l->volume_db += (db - l->volume_db) * w;
            }
    }
    for (ZoneFilter& f : out.filters) {
        const float lp = std::exp(f.lowpass_hz), hp = std::exp(f.highpass_hz);
        f.lowpass_hz = lp >= kLowpassOffHz - 1 ? 0.0f : lp;
        f.highpass_hz = hp <= kHighpassOffHz + 0.01f ? 0.0f : hp;
    }
}

// ---------- the director ----------

BusId Engine::Impl::bus_by_hash(schema::StringId id) const noexcept {
    if (id.empty()) return kMasterBus;
    const std::string_view name = schema::intern_text(id);
    if (name.empty()) return 0xFFFFFFFFu;
    if (name == "master") return kMasterBus;
    for (std::size_t i = 1; i < buses.size(); ++i) if (buses[i].desc.id == name) return static_cast<BusId>(i);
    return 0xFFFFFFFFu;
}

void Engine::Impl::zone_issue(std::uint64_t entity, std::string_view what) {
    const std::uint64_t key = core::hash_combine(entity, core::fnv1a64(what));
    if (std::find(zone_warned.begin(), zone_warned.end(), key) != zone_warned.end()) return;
    zone_warned.push_back(key);
    std::string line = "AudioZone " + hex_id(entity) + ": " + std::string(what);
    core::emit(core::Severity::Warning, "audio", line);
    env.issues.push_back(std::move(line));
}

void Engine::Impl::check_zone_names(ZoneState& z, bool report) {
    const auto issue = [&](const std::string& what) { if (report) zone_issue(z.entity, what); };
    if ((z.behaviours & kZoneFilter) != 0 && bus_by_hash(z.filter_bus) == 0xFFFFFFFFu) {
        z.behaviours &= ~static_cast<std::uint32_t>(kZoneFilter);
        issue("filter bus " + std::string(schema::intern_text(z.filter_bus)) + " does not exist; its filter is off");
    }
    if ((z.behaviours & kZoneSnapshot) != 0) {
        const std::string_view name = schema::intern_text(z.snapshot);
        const auto it = std::find_if(snapshots.begin(), snapshots.end(), [&](const Snapshot& s) { return !name.empty() && s.name == name; });
        if (it == snapshots.end()) {
            z.behaviours &= ~static_cast<std::uint32_t>(kZoneSnapshot);
            issue("snapshot " + std::string(name) + " does not exist; its snapshot is off");
        } else if (it->weight.bound()) {
            z.behaviours &= ~static_cast<std::uint32_t>(kZoneSnapshot);
            issue("snapshot " + std::string(name) + " has its own weight curve and is driven by its parameter alone; the zone's snapshot is off");
        }
    }
    if ((z.behaviours & kZoneBusVolumes) != 0) {
        std::uint32_t kept = 0;
        for (std::uint32_t e = 0; e < std::min(z.bus_volume_count, kMaxZoneBusVolumes); ++e) {
            if (bus_by_hash(z.bus_volumes[e].bus) == 0xFFFFFFFFu) { issue("bus " + std::string(schema::intern_text(z.bus_volumes[e].bus)) + " of its bus volumes does not exist; that entry is off"); continue; }
            z.bus_volumes[kept++] = z.bus_volumes[e];
        }
        z.bus_volume_count = kept;
    }
    if ((z.behaviours & kZoneAmbience) != 0 && z.ambience == 0) z.behaviours &= ~static_cast<std::uint32_t>(kZoneAmbience);
    if ((z.behaviours & kZoneSurfaces) != 0 && !z.surface_override.empty() && !surface_known(z.surface_override)) {
        issue("surface " + std::string(schema::intern_text(z.surface_override)) + " is not in the surface table; its override is off");
        z.surface_override = {};
    }
}

void Engine::set_environment(const EnvironmentFrame& frame) {
    Impl& m = *impl_;
    m.zone_states.assign(frame.zones.begin(), frame.zones.end());
    m.portal_states.assign(frame.portals.begin(), frame.portals.end());
    m.zone_depth = frame.depth;
    m.zone_depth_user = frame.depth != nullptr ? frame.depth_user : nullptr;
    m.zone_world = frame.world;
    // a name that resolves to nothing turns that behaviour off for the zone, said once per zone and name
    for (ZoneState& z : m.zone_states) m.check_zone_names(z, true);
}

const EnvironmentState& Engine::environment() const noexcept { return impl_->env; }

std::span<const ZoneState> Engine::zones() const noexcept { return impl_->zone_states; }

void Engine::zones_at(Vec3 point, ZoneFold& out) const {
    const Impl& m = *impl_;
    resolve_zones(m.zone_states, point, out, m.zone_depth, m.zone_depth_user);
}

void Engine::Impl::tick_zones() {
    JAGE_PROFILE_ZONE("audio.environment", "audio");
    for (BusRec& b : buses) { b.zone_db = 0; b.zone_lp = 0; b.zone_hp = 0; }
    zone_layers.clear();
    env.zones = static_cast<std::uint32_t>(zone_states.size());
    if (!has_listener || zone_states.empty()) { env.listener.clear(); return; }
    resolve_zones(zone_states, listener.position, env.listener, zone_depth, zone_depth_user);
    for (const std::uint64_t e : env.listener.skipped) zone_issue(e, "its Collider shape has no convex collider in a world with physics; skipped");
    for (const ZoneFilter& f : env.listener.filters) {
        const BusId b = bus_by_hash(f.bus);
        if (b >= buses.size()) continue;
        buses[b].zone_lp = f.lowpass_hz;
        buses[b].zone_hp = f.highpass_hz;
        buses[b].zone_db += f.gain_db;
    }
    for (const ZoneBusLevel& l : env.listener.buses) {
        const BusId b = bus_by_hash(l.bus);
        if (b < buses.size()) buses[b].zone_db += l.volume_db;
    }
    for (const ZoneWeight& zw : env.listener.zones) {
        const ZoneState& z = zone_states[zw.zone];
        if ((z.behaviours & kZoneSnapshot) == 0 || !(zw.snapshot > 0)) continue;
        const std::string_view name = schema::intern_text(z.snapshot);
        for (std::uint32_t i = 0; i < snapshots.size(); ++i)
            if (snapshots[i].name == name && !snapshots[i].weight.bound()) zone_layers.push_back(ZoneLayer{i, zw.snapshot * std::clamp(z.snapshot_weight, 0.0f, 1.0f)});
    }
}

void Engine::Impl::tick_slots() {
    JAGE_PROFILE_ZONE("audio.slots", "audio");
    const std::size_t count = std::min<std::size_t>(mixer != nullptr ? mixer->reverb_slots : std::clamp<std::uint32_t>(desc.reverb_slots, 1, kMaxReverbSlots), std::max<std::uint32_t>(1, slot_limit));
    if (reverb_slots.size() != count) reverb_slots.assign(count, ReverbSlot{});
    // the reverbs at the listener in fold order from the top: each zone's, then the probe's under all zones
    wanted.clear();
    std::uint32_t rank = 0;
    for (std::size_t k = env.listener.zones.size(); k-- > 0;) {
        const ZoneWeight& zw = env.listener.zones[k];
        const ZoneState& z = zone_states[zw.zone];
        if ((z.behaviours & kZoneReverb) == 0 || z.reverb == ReverbPreset::Off || !(zw.reverb > 0)) continue;
        wanted.push_back(Wanted{SlotOwner::Zone, z.entity, z.reverb_params, zw.reverb, rank++, -1});
    }
    if (env.probe && env.listener.base > 0) wanted.push_back(Wanted{SlotOwner::Probe, 0, env.probe_params, env.listener.base, rank++, -1});
    // then the rooms away from the listener by their voices' sends, heard through their chains
    for (const RoomInfo& room : env.rooms) {
        const ZoneState& z = zone_states[room.zone];
        if (z.reverb == ReverbPreset::Off || !(room.demand > 0) || !(std::max(room.return_gain, room.listener_share) > 0)) continue;
        if (std::any_of(wanted.begin(), wanted.end(), [&](const Wanted& w) { return w.owner == SlotOwner::Zone && w.entity == room.entity; })) continue;
        wanted.push_back(Wanted{SlotOwner::Zone, room.entity, z.reverb_params, room.demand, rank++, -1, 1});
    }
    // the strongest keep or take a slot; a slot that lost its owner frees once its tail is silent
    for (std::size_t s = 0; s < reverb_slots.size(); ++s) {
        ReverbSlot& r = reverb_slots[s];
        if (r.releasing && mixer != nullptr && !mixer->slot_fb[s].busy.load(std::memory_order_relaxed) && mixer->slot_fb[s].peak.load(std::memory_order_relaxed) < kSlotSilence) r = ReverbSlot{};
        if (r.releasing && mixer == nullptr) r = ReverbSlot{};
    }
    std::sort(wanted.begin(), wanted.end(), [](const Wanted& a, const Wanted& b) {
        if (a.tier != b.tier) return a.tier < b.tier;
        return a.weight != b.weight ? a.weight > b.weight : a.order < b.order;
    });
    std::array<bool, kMaxReverbSlots> keep{};
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        Wanted& w = wanted[i];
        for (std::size_t s = 0; s < reverb_slots.size(); ++s) {
            ReverbSlot& r = reverb_slots[s];
            if (r.owner != w.owner || r.entity != w.entity) continue;
            if (i < reverb_slots.size()) { w.slot = static_cast<int>(s); keep[s] = true; r.releasing = false; }
            break;
        }
    }
    for (std::size_t s = 0; s < reverb_slots.size(); ++s)
        if (reverb_slots[s].owner != SlotOwner::Free && !keep[s]) reverb_slots[s].releasing = true;
    refused.clear();
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        Wanted& w = wanted[i];
        if (w.slot >= 0) continue;
        if (i < reverb_slots.size())
            for (std::size_t s = 0; s < reverb_slots.size(); ++s) {
                ReverbSlot& r = reverb_slots[s];
                if (r.owner != SlotOwner::Free) continue;
                r = ReverbSlot{};
                r.owner = w.owner;
                r.entity = w.entity;
                w.slot = static_cast<int>(s);
                break;
            }
        if (w.slot < 0) refused.push_back(w.owner == SlotOwner::Probe ? ~std::uint64_t{0} : w.entity);
    }
    for (const std::uint64_t owner : refused)
        if (std::find(refused_before.begin(), refused_before.end(), owner) == refused_before.end()) {
            if (env.slots_refused == 0) core::emit(core::Severity::Info, "audio", "more reverbs at the listener than reverb slots (settings.audio.reverb_slots " + std::to_string(reverb_slots.size()) + "); the weakest send to the next reverb of their fold");
            ++env.slots_refused;
        }
    refused_before.swap(refused);
    // a refused reverb's weight goes to the next reverb of the fold that runs
    std::sort(wanted.begin(), wanted.end(), [](const Wanted& a, const Wanted& b) { return a.order < b.order; });
    for (ReverbSlot& r : reverb_slots) r.send = 0;
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        if (wanted[i].tier != 0) {
            if (wanted[i].slot >= 0) reverb_slots[static_cast<std::size_t>(wanted[i].slot)].params = wanted[i].params;
            continue;
        }
        std::size_t j = i;
        while (j < wanted.size() && (wanted[j].slot < 0 || wanted[j].tier != 0)) ++j;
        if (j == wanted.size()) continue;
        ReverbSlot& r = reverb_slots[static_cast<std::size_t>(wanted[j].slot)];
        r.send += wanted[i].weight;
        if (j == i) r.params = wanted[i].params;
    }
    // which slots rooms own, and each room's slot
    for (RoomInfo& room : env.rooms) room.slot = -1;
    for (std::size_t s = 0; s < reverb_slots.size(); ++s) {
        ReverbSlot& r = reverb_slots[s];
        r.room = false;
        if (r.owner != SlotOwner::Zone || r.releasing) continue;
        for (std::size_t k = 0; k < env.rooms.size(); ++k)
            if (env.rooms[k].entity == r.entity) { r.room = true; env.rooms[k].slot = static_cast<int>(s); }
    }
    // the listener's sends: the three slots with the largest weight, ties to the lower slot
    listener_send_count = 0;
    for (std::size_t s = 0; s < reverb_slots.size(); ++s) {
        const ReverbSlot& r = reverb_slots[s];
        if (r.owner == SlotOwner::Free || r.releasing || !(r.send > 0)) continue;
        const Send add{static_cast<std::uint8_t>(s), std::min(1.0f, r.send)};
        std::uint32_t at = listener_send_count;
        while (at > 0 && listener_sends[at - 1].weight < add.weight) --at;
        if (at >= kVoiceSends) continue;
        for (std::uint32_t k = std::min<std::uint32_t>(listener_send_count, kVoiceSends - 1); k > at; --k) listener_sends[k] = listener_sends[k - 1];
        listener_sends[at] = add;
        listener_send_count = std::min<std::uint32_t>(listener_send_count + 1, kVoiceSends);
    }
    // the returns: the front pair, and for a room the listener's share of it plus the rest through its best chain from the chain's pan
    for (std::size_t s = 0; s < reverb_slots.size(); ++s) {
        ReverbSlot& r = reverb_slots[s];
        float front[2][kMaxOutputChannels]{};
        if (channels >= 2) { front[0][0] = 1; front[1][1] = 1; }
        else { front[0][0] = 0.5f; front[1][0] = 0.5f; }
        std::memcpy(r.ret, front, sizeof front);
        if (!r.room) continue;
        for (std::size_t k = 0; k < env.rooms.size(); ++k) {
            if (env.rooms[k].entity != r.entity) continue;
            const float share = env.rooms[k].listener_share;
            const RoomReturn rr = k < room_returns.size() ? room_returns[k] : RoomReturn{};
            const PanGains g = pan(listener_local(listener, rr.pan), channels, rr.spread);
            for (std::uint32_t o = 0; o < channels && o < kMaxOutputChannels; ++o) {
                const float way = (1 - share) * rr.gain * (channels >= 2 ? g.g[o] : 0.5f);
                r.ret[0][o] = share * front[0][o] + way;
                r.ret[1][o] = share * front[1][o] + way;
            }
        }
    }
    // the slots' parameters and returns reach the mixer when they change; a new owner starts on a cleared reverb
    for (std::size_t s = 0; s < reverb_slots.size(); ++s) {
        ReverbSlot& r = reverb_slots[s];
        if (r.owner == SlotOwner::Free || r.releasing || mixer == nullptr) continue;
        bool ret_moved = false;
        for (std::size_t i = 0; i < 2 && !ret_moved; ++i)
            for (std::size_t o = 0; o < kMaxOutputChannels && !ret_moved; ++o) ret_moved = std::fabs(r.ret[i][o] - r.sent_ret[i][o]) > 1e-4f;
        const bool params_moved = r.fresh || !r.sent_any || !(r.params == r.sent);
        if (!params_moved && !ret_moved) continue;
        Command c;
        c.type = CommandType::Slot;
        c.slot_cmd = SlotCommand{};
        c.slot_cmd.slot = static_cast<std::uint8_t>(s);
        c.slot_cmd.bus = static_cast<std::uint8_t>(return_bus < buses.size() ? return_bus : kMasterBus);
        c.slot_cmd.set = params_moved;
        c.slot_cmd.reset = r.fresh;
        c.slot_cmd.params = r.params;
        std::memcpy(c.slot_cmd.ret, r.ret, sizeof r.ret);
        if (!push(c)) continue;
        r.fresh = false;
        r.sent_any = true;
        r.sent = r.params;
        std::memcpy(r.sent_ret, r.ret, sizeof r.ret);
    }
    // what a listener send carries: the gains of the voice's bus chain below the return bus
    const bool solo = any_solo();
    for (std::size_t i = 0; i < buses.size(); ++i) {
        float g = 1;
        for (std::int32_t a = static_cast<std::int32_t>(i), n = 0; a > 0 && static_cast<std::size_t>(a) < buses.size() && n < static_cast<int>(kMaxBuses); a = buses[static_cast<std::size_t>(a)].parent, ++n)
            g *= bus_gain(static_cast<std::size_t>(a), solo).gain;
        buses[i].send_chain = g;
    }
    env.sends = listener_send_count;
    for (std::uint32_t k = 0; k < kVoiceSends; ++k) {
        env.send_slot[k] = k < listener_send_count ? listener_sends[k].slot : std::uint8_t{0};
        env.send_weight[k] = k < listener_send_count ? listener_sends[k].weight : 0.0f;
    }
    env.slots.resize(reverb_slots.size());
    for (std::size_t s = 0; s < reverb_slots.size(); ++s) {
        const ReverbSlot& r = reverb_slots[s];
        SlotState& o = env.slots[s];
        o.owner = r.owner;
        o.entity = r.entity;
        o.releasing = r.releasing;
        o.params = r.params;
        o.send = r.owner != SlotOwner::Free && !r.releasing ? std::min(1.0f, r.send) : 0.0f;
        o.peak = mixer != nullptr ? mixer->slot_fb[s].peak.load(std::memory_order_relaxed) : 0.0f;
        o.chain = s < slot_chains.size() ? slot_chains[s].chain : 0;
        o.levels.clear();
        if (s < slot_chains.size() && slot_chains[s].live != nullptr)
            for (std::uint32_t k = 0; k < slot_chains[s].live->size(); ++k) o.levels.push_back(slot_chains[s].live->level(k));
    }
}

void tick_ambience(Engine& e, double dt) {
    Engine::Impl& m = e.impl();
    for (Engine::Impl::Ambience& a : m.ambiences) a.seen = false;
    for (const ZoneWeight& zw : m.env.listener.zones) {
        const ZoneState& z = m.zone_states[zw.zone];
        if ((z.behaviours & kZoneAmbience) == 0 || z.ambience == 0) continue;
        const float gain = zw.ambience * std::clamp(z.ambience_volume, 0.0f, 1.0f);
        if (!(gain > 0)) continue;
        auto it = std::find_if(m.ambiences.begin(), m.ambiences.end(), [&](const Engine::Impl::Ambience& a) { return a.entity == z.entity; });
        if (it == m.ambiences.end()) { m.ambiences.push_back(Engine::Impl::Ambience{z.entity, z.ambience}); it = m.ambiences.end() - 1; }
        it->seen = true;
        it->silent_for = 0;
        const Vec3 at{z.world[12], z.world[13], z.world[14]};
        if (it->group != z.ambience) { e.stop(it->voice); it->voice = {}; it->group = z.ambience; }  // a live zone's loop changed
        if (!e.active(it->voice)) {
            PlayOptions o;
            o.position = at;
            o.volume_scale = gain;
            o.loop = true;
            it->voice = e.play(z.ambience, o);
        } else {
            e.set_volume_scale(it->voice, gain);
            e.set_position(it->voice, at);
        }
    }
    // a zone the listener left keeps its loop silent for the hold, so a listener on the border does not restart it
    for (auto it = m.ambiences.begin(); it != m.ambiences.end();) {
        if (it->seen) { ++it; continue; }
        it->silent_for += static_cast<float>(dt);
        if (static_cast<double>(it->silent_for) >= kAmbienceHold || !e.active(it->voice)) {
            e.stop(it->voice);
            it = m.ambiences.erase(it);
            continue;
        }
        e.set_volume_scale(it->voice, 0);
        ++it;
    }
}

core::json::Value fold_value(const ZoneFold& fold, std::span<const ZoneState> zones) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    Array zs;
    for (const ZoneWeight& zw : fold.zones) {
        Object o;
        o.emplace_back("entity", hex_id(zw.entity));
        if (zw.zone < zones.size()) o.emplace_back("priority", static_cast<std::int64_t>(zones[zw.zone].priority));
        o.emplace_back("weight", static_cast<double>(zw.weight));
        Object eff;
        const std::uint32_t b = zw.zone < zones.size() ? zones[zw.zone].behaviours : 0;
        if ((b & kZoneReverb) != 0) eff.emplace_back("reverb", static_cast<double>(zw.reverb));
        if ((b & kZoneFilter) != 0) eff.emplace_back("filter", static_cast<double>(zw.filter));
        if ((b & kZoneSnapshot) != 0) eff.emplace_back("snapshot", static_cast<double>(zw.snapshot));
        if ((b & kZoneAmbience) != 0) eff.emplace_back("ambience", static_cast<double>(zw.ambience));
        if ((b & kZoneSurfaces) != 0) eff.emplace_back("surfaces", static_cast<double>(zw.surfaces));
        if ((b & kZoneBusVolumes) != 0 && zw.zone < zones.size()) {
            Array bv;
            for (std::uint32_t e = 0; e < std::min(zones[zw.zone].bus_volume_count, kMaxZoneBusVolumes); ++e) {
                Object x;
                x.emplace_back("bus", std::string(schema::intern_text(zones[zw.zone].bus_volumes[e].bus)));
                x.emplace_back("weight", static_cast<double>(zw.bus_volumes[e]));
                bv.emplace_back(std::move(x));
            }
            eff.emplace_back("bus_volumes", std::move(bv));
        }
        o.emplace_back("effective", std::move(eff));
        zs.emplace_back(std::move(o));
    }
    Array fs;
    for (const ZoneFilter& f : fold.filters) {
        Object o;
        o.emplace_back("bus", f.bus.empty() ? std::string("master") : std::string(schema::intern_text(f.bus)));
        o.emplace_back("lowpass_hz", static_cast<double>(f.lowpass_hz));
        o.emplace_back("highpass_hz", static_cast<double>(f.highpass_hz));
        o.emplace_back("gain_db", static_cast<double>(f.gain_db));
        fs.emplace_back(std::move(o));
    }
    Array bs;
    for (const ZoneBusLevel& l : fold.buses) {
        Object o;
        o.emplace_back("bus", l.bus.empty() ? std::string("master") : std::string(schema::intern_text(l.bus)));
        o.emplace_back("volume_db", static_cast<double>(l.volume_db));
        bs.emplace_back(std::move(o));
    }
    Array sk;
    for (const std::uint64_t e : fold.skipped) sk.emplace_back(hex_id(e));
    Object out;
    out.emplace_back("zones", std::move(zs));
    out.emplace_back("filters", std::move(fs));
    out.emplace_back("bus_volumes", std::move(bs));
    out.emplace_back("base_reverb", static_cast<double>(fold.base));
    out.emplace_back("skipped", std::move(sk));
    return Value(std::move(out));
}

core::json::Value environment_value(const Engine& e) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    const EnvironmentState& env = e.environment();
    Object out;
    out.emplace_back("listener", fold_value(env.listener, e.zones()));
    Array slots;
    for (std::size_t s = 0; s < env.slots.size(); ++s) {
        const SlotState& st = env.slots[s];
        Object o;
        o.emplace_back("slot", static_cast<std::int64_t>(s));
        o.emplace_back("owner", st.owner == SlotOwner::Zone ? "zone" : st.owner == SlotOwner::Probe ? "probe" : "free");
        if (st.owner == SlotOwner::Zone) o.emplace_back("entity", hex_id(st.entity));
        o.emplace_back("releasing", st.releasing);
        o.emplace_back("send", static_cast<double>(st.send));
        o.emplace_back("peak", static_cast<double>(st.peak));
        if (st.owner != SlotOwner::Free) {
            const EffectChainDesc* chain = st.chain != 0 ? e.chain(st.chain) : nullptr;
            o.emplace_back("chain", chain != nullptr ? chain->id : std::string());
            Array levels;
            for (const EffectLevel& l : st.levels) {
                Object x;
                x.emplace_back("id", l.id);
                x.emplace_back("type", std::string(dsp::effect_type_name(l.type)));
                x.emplace_back("peak", static_cast<double>(l.peak));
                x.emplace_back("rms", static_cast<double>(l.rms));
                if (l.type == dsp::EffectType::Compressor) x.emplace_back("reduction_db", static_cast<double>(l.reduction_db));
                x.emplace_back("bypass", l.bypass);
                levels.emplace_back(std::move(x));
            }
            o.emplace_back("levels", std::move(levels));
            Object p;
            p.emplace_back("decay", static_cast<double>(st.params.decay));
            p.emplace_back("wet", static_cast<double>(st.params.wet));
            p.emplace_back("damping", static_cast<double>(st.params.damping));
            p.emplace_back("pre_delay", static_cast<double>(st.params.pre_delay));
            p.emplace_back("size", static_cast<double>(st.params.size));
            o.emplace_back("reverb", std::move(p));
        }
        slots.emplace_back(std::move(o));
    }
    out.emplace_back("slots", std::move(slots));
    Array sends;
    for (std::uint32_t k = 0; k < env.sends && k < kVoiceSends; ++k) {
        Object o;
        o.emplace_back("slot", static_cast<std::int64_t>(env.send_slot[k]));
        o.emplace_back("weight", static_cast<double>(env.send_weight[k]));
        sends.emplace_back(std::move(o));
    }
    out.emplace_back("sends", std::move(sends));
    out.emplace_back("zones", static_cast<std::int64_t>(env.zones));
    out.emplace_back("slots_refused", static_cast<std::int64_t>(env.slots_refused));
    out.emplace_back("probe", env.probe);
    out.emplace_back("rooms", rooms_value(env));
    Array issues;
    for (const std::string& i : env.issues) issues.emplace_back(i);
    out.emplace_back("issues", std::move(issues));
    return Value(std::move(out));
}

}  // namespace jage::audio
