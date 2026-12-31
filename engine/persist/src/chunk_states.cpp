// A streamed chunk's state across its deactivation: captured before its destroy, re-applied after its next commit.
#include "jage/persist/chunk_states.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"

namespace jage::persist {

namespace {

using core::json::Object;
using core::json::Value;

std::string state_key(std::string_view world, std::uint64_t stable) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(stable));
    return "chunkstate/" + std::string(world) + "/" + buf;
}

// A child's record without the origin it names: what its capture is compared by, so a child a move of the origin left alone is no
// change. Only the child mark ends a record with these bytes; a root's numbers change with the move anyway.
std::string unplaced(std::string_view text) {
    constexpr std::string_view kChild = R"(,"child":true})", kOrigin = R"(,"origin":[)";
    const std::size_t at = text.ends_with(kChild) ? text.rfind(kOrigin) : std::string_view::npos;
    return at == std::string_view::npos ? std::string(text) : std::string(text.substr(0, at)) + '}';
}

std::string commit_text(const ecs::World& w, ecs::Entity e) {
    std::string out, error;
    return capture_text(w, e, EntityRecord{}, out, error) ? unplaced(out) : std::string();
}

}  // namespace

bool ChunkStates::unread(std::uint64_t stable) const noexcept {
    const ObjectState* s = objects_.empty() ? nullptr : find(stable);
    return s != nullptr && s->unread;
}

bool ChunkStates::apply(ecs::World& w, std::uint32_t chunk, ecs::Entity e, std::uint64_t stable, ObjectState& s) {
    MigrationReport report;
    if (apply_record(w, e, s.record, report, true)) {
        kept_places_ += report.kept_place;
        s.unread = false;
        w.set_enabled(e, s.enabled);
        return true;
    }
    if (!s.unread)
        core::emit(core::Severity::Error, "persist", "the record of object " + std::to_string(stable) + " in chunk " + std::to_string(chunk) + " does not apply: " +
                                                         (report.issues.empty() ? std::string("no reason given") : report.issues.front()) +
                                                         "; the record stays in the store as it is, and nothing about the object is saved until a build reads it");
    s.unread = true;
    return false;
}

void ChunkStates::bind(streaming::Residency& residency) {
    residency_ = &residency;
    const std::uint32_t n = residency.index() != nullptr ? residency.index()->unit_count() : 0;
    foreign_.resize(n);
    commits_.resize(n);
    adopted_.resize(n);
    snapshots_.resize(n);
}

void ChunkStates::size_for(std::uint32_t chunk) {
    if (chunk < foreign_.size()) return;
    foreign_.resize(chunk + 1);
    commits_.resize(chunk + 1);
    adopted_.resize(chunk + 1);
    snapshots_.resize(chunk + 1);
}

const ObjectState* ChunkStates::find(std::uint64_t stable) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = objects_.find(stable);
    return it == objects_.end() ? nullptr : &it->second;
}

void ChunkStates::foreign(std::uint32_t chunk, std::uint64_t stable) {
    size_for(chunk);
    std::vector<std::uint64_t>& f = foreign_[chunk];
    if (std::find(f.begin(), f.end(), stable) == f.end()) f.push_back(stable);
}

void ChunkStates::adopted(std::uint32_t chunk, ecs::Entity e, std::uint64_t stable, bool spawned) {
    size_for(chunk);
    adopted_[chunk].push_back(Adopted{e, stable, spawned});
    adopted_ids_.insert(e.id());
}

void ChunkStates::tombstone(std::uint32_t chunk, std::uint64_t stable) {
    if (unread(stable)) {
        objects_[stable].away = false;
        return;
    }
    ObjectState& s = objects_[stable];
    s = ObjectState{};
    s.owner = chunk;
    s.destroyed = true;
    dirty_.insert(stable);
    ++counters_.destroyed;
}

// An entity standing in another activated chunk goes to it with its subtree, and stays alive.
void ChunkStates::reown(ecs::World& w, std::uint32_t from, std::uint32_t to, ecs::Entity e, std::uint64_t stable, bool spawned) {
    if (!residency_->adopt(w, to, e)) return;
    adopted(to, e, stable, spawned);
    if (spawned) {
        size_for(to);
        if (std::erase(snapshots_[from], stable) != 0) snapshots_[to].push_back(stable);
    } else if (unread(stable)) {
        objects_[stable].away = true;
    } else {
        ObjectState& s = objects_[stable];
        s = ObjectState{};
        s.owner = to;
        s.live = true;
        dirty_.insert(stable);
    }
    ++counters_.reowned;
    const auto kids = ecs::children_of(w, e);
    const std::vector<schema::EntityRef> children(kids.begin(), kids.end());
    for (const schema::EntityRef c : children) {
        const ecs::Entity child = ecs::Entity::from_id(c.id);
        const scene::SceneOwner* o = w.get_read<scene::SceneOwner>(child);
        const ecs::StableId* id = w.get_read<ecs::StableId>(child);
        if (o != nullptr && o->scene == scene::chunk_owner(from) && id != nullptr) reown(w, from, to, child, id->value, false);
    }
}

void ChunkStates::handle(ecs::World& w, std::uint32_t chunk, ecs::Entity e, std::uint64_t stable, bool from_package, std::size_t row, bool spawned) {
    ++counters_.checked;
    const scene::SceneOwner* o = w.get_read<scene::SceneOwner>(e);
    if (o == nullptr || o->scene != scene::chunk_owner(chunk)) return;
    if (unread(stable)) {
        objects_[stable].away = false;
        return;
    }
    std::uint32_t target = chunk;
    if (!w.has<ecs::Parent>(e))
        if (schema::Vec3d stands; scene::place_of(w, e, stands)) {
            // the unit of the same layer in the chunk it stands in, when that chunk holds content on the layer
            const streaming::WorldIndex& index = *residency_->index();
            grid_.update(w);
            stands = grid_.from_world(stands);
            const std::uint32_t at = index.locate(stands.x, stands.y, stands.z);
            const std::uint32_t unit = at == streaming::kNoChunk ? at : index.unit_of(at, index.unit_layer(chunk));
            if (unit != streaming::kNoChunk && index.unit_present(unit)) target = unit;
        }
    if (target != chunk && residency_->activated(target)) {
        reown(w, chunk, target, e, stable, spawned);
        return;
    }
    if (from_package && target == chunk && !changed(w, chunk, e, stable, row)) return;
    ObjectState s;
    s.owner = target;
    s.enabled = w.enabled(e);
    s.spawned = spawned;
    std::string error;
    if (!capture_entity(w, e, s.record, error)) return;
    objects_[stable] = std::move(s);
    dirty_.insert(stable);
    ++counters_.captured;
    if (!from_package || target != chunk) foreign(target, stable);
}

bool ChunkStates::changed(const ecs::World& w, std::uint32_t chunk, ecs::Entity e, std::uint64_t stable, std::size_t row) const {
    const Commit& cm = commits_[chunk];
    if (row < cm.restored.size() && cm.restored[row] != 0) return true;
    if (row < cm.enabled.size() && (w.enabled(e) ? 1 : 0) != cm.enabled[row]) return true;
    if (w.unwritten(e)) return false;
    const auto at = cm.written.find(stable);
    return at == cm.written.end() || at->second != commit_text(w, e);
}

namespace {

// A state's stored text; the record's own text, when it has one, goes in as it is.
std::string state_text(const ObjectState& s, const std::string* record) {
    Object o;
    o.emplace_back("owner", Value(static_cast<std::int64_t>(s.owner)));
    o.emplace_back("live", Value(s.live));
    o.emplace_back("destroyed", Value(s.destroyed));
    o.emplace_back("enabled", Value(s.enabled));
    if (s.spawned) o.emplace_back("spawned", Value(true));
    std::string text = stored_json(Value(std::move(o)));
    if (record != nullptr) {
        text.pop_back();
        text += ",\"record\":";
        text += *record;
        text += '}';
    }
    return text;
}

}  // namespace

void ChunkStates::put(std::string_view world, std::uint64_t stable, const ObjectState& s, KvBatch& batch) {
    if (s.live || s.destroyed) {
        batch.put(state_key(world, stable), state_text(s, nullptr));
        return;
    }
    const std::string record = record_text(s.record);
    batch.put(state_key(world, stable), state_text(s, &record));
}

void ChunkStates::snapshot(ecs::World& w, std::string_view world, KvBatch& batch, std::uint32_t first, std::uint32_t count) {
    JAGE_PROFILE_ZONE("persist.chunk.snapshot", "persist");
    const std::uint32_t end = static_cast<std::uint32_t>(std::min<std::uint64_t>(commits_.size(), std::uint64_t{first} + count));
    ++counters_.snapshots;
    // the rows to store, in chunk and row order; each live one is captured once, all of them together on the job system
    struct Row {
        std::uint64_t stable = 0;
        bool destroyed = false, enabled = true, spawned = false;
        const std::string* commit = nullptr;  // the commit's capture: an equal capture is not stored
        std::size_t capture = 0;
    };
    std::vector<Row> rows;
    std::vector<ecs::Entity> es;
    std::vector<std::pair<std::uint32_t, std::size_t>> chunks;  // a chunk and the end of its rows
    for (std::uint32_t c = first; c < end; ++c) {
        if (!residency_->activated(c)) continue;
        const Commit& cm = commits_[c];
        const auto take = [&](ecs::Entity e, std::uint64_t stable, bool from_package, std::size_t row, bool is_spawned) {
            if (unread(stable)) return;
            if (!w.alive(e)) {
                // a package row gone with a saved state is held elsewhere; a dead runtime-spawned entity is erased via snapshots_ below
                if (from_package) {
                    if (!objects_.contains(stable)) rows.push_back(Row{stable, true, true, false, nullptr, 0});
                } else if (!is_spawned) {
                    rows.push_back(Row{stable, true, true, false, nullptr, 0});
                }
                return;
            }
            const scene::SceneOwner* o = w.get_read<scene::SceneOwner>(e);
            if (o == nullptr || o->scene != scene::chunk_owner(c)) return;
            const std::string* commit = nullptr;
            if (from_package) {
                const bool forced = (row < cm.restored.size() && cm.restored[row] != 0) || (row < cm.enabled.size() && (w.enabled(e) ? 1 : 0) != cm.enabled[row]);
                if (!forced) {
                    if (w.unwritten(e)) return;
                    if (const auto at = cm.written.find(stable); at != cm.written.end()) commit = &at->second;
                }
            }
            rows.push_back(Row{stable, false, w.enabled(e), is_spawned, commit, es.size()});
            es.push_back(e);
        };
        if (const streaming::ServerPackage* pkg = residency_->package(c)) {
            const auto unit_rows = residency_->rows(c);
            for (const streaming::StableEntry& se : pkg->stable)
                if (se.kind == static_cast<std::uint32_t>(streaming::StableKind::Row) && se.index < unit_rows.size()) take(unit_rows[se.index], se.stable, true, se.index, false);
        }
        for (const Adopted& a : adopted_[c]) take(a.entity, a.stable, false, SIZE_MAX, a.spawned);
        std::erase_if(adopted_[c], [&](const Adopted& a) {
            if (!a.spawned || w.alive(a.entity)) return false;
            adopted_ids_.erase(a.entity.id());
            return true;
        });
        chunks.emplace_back(c, rows.size());
    }
    std::vector<EntityRecord> records(es.size());
    std::vector<std::string> texts(es.size()), errors(es.size());
    capture_records(w, es, records, texts, errors);
    std::size_t from = 0;
    for (const auto& [c, until] : chunks) {
        std::vector<std::uint64_t> held;
        for (std::size_t i = from; i < until; ++i) {
            const Row& r = rows[i];
            ObjectState s;
            s.owner = c;
            if (r.destroyed) {
                s.destroyed = true;
                batch.put(state_key(world, r.stable), state_text(s, nullptr));
            } else {
                const std::string& text = texts[r.capture];
                if (text.empty() || (r.commit != nullptr && *r.commit == unplaced(text))) continue;
                s.enabled = r.enabled;
                s.spawned = r.spawned;
                batch.put(state_key(world, r.stable), state_text(s, &text));
            }
            held.push_back(r.stable);
        }
        from = until;
        std::sort(held.begin(), held.end());
        for (const std::uint64_t stable : snapshots_[c])
            if (!std::binary_search(held.begin(), held.end(), stable) && !objects_.contains(stable)) batch.erase(state_key(world, stable));
        snapshots_[c] = std::move(held);
    }
    counters_.snapshot_chunks_max = std::max(counters_.snapshot_chunks_max, static_cast<std::uint64_t>(chunks.size()));
}

void ChunkStates::deactivating(ecs::World& w, std::uint32_t chunk) {
    JAGE_PROFILE_ZONE("persist.chunk.capture", "persist");
    const std::int64_t t0 = platform::thread_cpu_ns();
    size_for(chunk);
    ++counters_.deactivations;
    const streaming::ServerPackage* pkg = residency_->package(chunk);
    const std::vector<ecs::Entity> rows(residency_->rows(chunk).begin(), residency_->rows(chunk).end());
    if (pkg != nullptr)
        for (const streaming::StableEntry& se : pkg->stable) {
            if (se.kind != static_cast<std::uint32_t>(streaming::StableKind::Row) || se.index >= rows.size()) continue;
            const ecs::Entity e = rows[se.index];
            if (!w.alive(e)) {
                // the activation removed a row another chunk holds the state of; only a row the world destroyed becomes a tombstone
                if (!objects_.contains(se.stable)) tombstone(chunk, se.stable);
                continue;
            }
            handle(w, chunk, e, se.stable, true, se.index, false);
        }
    std::vector<Adopted> taken;
    taken.swap(adopted_[chunk]);
    for (const Adopted& a : taken) {
        adopted_ids_.erase(a.entity.id());
        if (!w.alive(a.entity)) {
            if (!a.spawned) tombstone(chunk, a.stable);
        } else {
            handle(w, chunk, a.entity, a.stable, false, SIZE_MAX, a.spawned);
        }
    }
    commits_[chunk] = Commit{};
    // what the last snapshot stored of the chunk and its capture no longer holds goes from the store at the next write
    for (const std::uint64_t stable : snapshots_[chunk]) if (!objects_.contains(stable)) dirty_.insert(stable);
    snapshots_[chunk].clear();
    const std::int64_t ns = platform::thread_cpu_ns() - t0;
    counters_.capture_ns += ns;
    counters_.capture_ns_max = std::max(counters_.capture_ns_max, ns);
}

void ChunkStates::activated(ecs::World& w, std::uint32_t chunk) {
    JAGE_PROFILE_ZONE("persist.chunk.apply", "persist");
    const std::int64_t t0 = platform::thread_cpu_ns();
    size_for(chunk);
    ++counters_.activations;
    const streaming::ServerPackage* pkg = residency_->package(chunk);
    const std::vector<ecs::Entity> rows(residency_->rows(chunk).begin(), residency_->rows(chunk).end());
    Commit& cm = commits_[chunk];
    cm = Commit{};
    cm.enabled.assign(rows.size(), 1);
    cm.restored.assign(rows.size(), 0);
    if (pkg != nullptr)
        for (const streaming::StableEntry& se : pkg->stable) {
            if (se.kind != static_cast<std::uint32_t>(streaming::StableKind::Row) || se.index >= rows.size()) continue;
            const ecs::Entity e = rows[se.index];
            if (!w.alive(e)) continue;
            if (!objects_.empty())
                if (const auto it = objects_.find(se.stable); it != objects_.end()) {
                    ObjectState& s = it->second;
                    if (s.live || s.destroyed || s.away || s.owner != chunk) {
                        w.destroy(e);
                        ++counters_.removed;
                        continue;
                    }
                    if (apply(w, chunk, e, se.stable, s)) {
                        objects_.erase(it);
                        // the stored record stays until the chunk's next snapshot replaces or drops it
                        snapshots_[chunk].push_back(se.stable);
                        cm.restored[se.index] = 1;
                        ++counters_.applied;
                    }
                }
            cm.enabled[se.index] = w.enabled(e) ? 1 : 0;
            if (!w.unwritten(e)) cm.written.emplace(se.stable, commit_text(w, e));
        }
    std::vector<std::uint64_t> mine;
    mine.swap(foreign_[chunk]);
    for (const std::uint64_t stable : mine) {
        const auto it = objects_.find(stable);
        if (it == objects_.end() || it->second.owner != chunk || it->second.live || it->second.destroyed) continue;
        const streaming::StableEntry* se = pkg != nullptr ? pkg->find(stable) : nullptr;
        if (se != nullptr && se->kind == static_cast<std::uint32_t>(streaming::StableKind::Row)) continue;
        if (it->second.away) {
            foreign(chunk, stable);
            continue;
        }
        ecs::Entity e{};
        std::string error;
        const bool from_static = se != nullptr && se->kind == static_cast<std::uint32_t>(streaming::StableKind::Static);
        if (from_static) {
            e = residency_->promote(w, chunk, stable, error);
            ++counters_.promoted;
        } else {
            e = w.create<ecs::StableId>();
            w.get<ecs::StableId>(e)->value = stable;
            if (!residency_->adopt(w, chunk, e)) { w.destroy(e); continue; }
        }
        if (!w.alive(e)) continue;
        const bool is_spawned = it->second.spawned;
        if (!apply(w, chunk, e, stable, it->second)) {
            foreign(chunk, stable);
            if (from_static) adopted(chunk, e, stable, is_spawned);
            else w.destroy(e);  // nothing but its record says what it is
            continue;
        }
        if (!from_static) ++counters_.spawned;
        adopted(chunk, e, stable, is_spawned);
        if (is_spawned) {
            objects_.erase(it);
        } else {
            // live here now: its home chunk's row is removed when that chunk commits
            it->second = ObjectState{};
            it->second.owner = chunk;
            it->second.live = true;
        }
        snapshots_[chunk].push_back(stable);
    }
    if (kept_places_ != 0)
        core::emit(core::Severity::Warning, "persist", std::to_string(kept_places_) + " objects of chunk " + std::to_string(chunk) +
                                                           " have a record from before their WorldPosition: they keep its values and stand where the package has them");
    kept_places_ = 0;
    const std::int64_t ns = platform::thread_cpu_ns() - t0;
    counters_.apply_ns += ns;
    counters_.apply_ns_max = std::max(counters_.apply_ns_max, ns);
}

void ChunkStates::write(std::string_view world, KvBatch& batch) {
    for (const std::uint64_t stable : dirty_) {
        const auto it = objects_.find(stable);
        if (it == objects_.end()) {
            batch.erase(state_key(world, stable));
            continue;
        }
        put(world, stable, it->second, batch);
    }
    dirty_.clear();
}

std::uint64_t ChunkStates::capture(ecs::World& w, std::string_view world, KvBatch& batch) {
    const std::uint64_t number = ++captures_;
    const std::size_t from = batch.size(), prefix = state_key(world, 0).size() - 16;
    write(world, batch);
    snapshot(w, world, batch);
    for (std::size_t i = from; i < batch.size(); ++i) pending_[std::strtoull(batch.ops()[i].key.c_str() + prefix, nullptr, 16)] = number;
    // an id of an earlier capture this one did not touch: the store holds a key exactly for a state or a snapshot's row, and it is no row now
    for (auto& [stable, last] : pending_) {
        if (last == number) continue;
        last = number;
        if (const auto it = objects_.find(stable); it != objects_.end()) put(world, stable, it->second, batch);
        else batch.erase(state_key(world, stable));
    }
    return number;
}

void ChunkStates::stored(std::uint64_t capture) {
    if (capture > captures_) return;
    std::erase_if(pending_, [&](const auto& p) { return p.second <= capture; });
}

bool ChunkStates::read(std::string_view world, const KvStore& store, std::string& error) {
    bool ok = true;
    const std::string prefix = "chunkstate/" + std::string(world) + "/";
    store.scan(prefix, [&](const std::string& key, const std::string& text) {
        Value v;
        std::string why;
        ObjectState s;
        core::json::ParseError pe;
        if (!core::json::parse(text, v, pe) || v.type() != core::json::Type::Object) { error = key + ": the state does not parse"; ok = false; return; }
        const Value* owner = v.find("owner");
        s.owner = owner != nullptr ? static_cast<std::uint32_t>(owner->as_int()) : 0;
        if (const Value* x = v.find("live")) s.live = x->as_bool();
        if (const Value* x = v.find("destroyed")) s.destroyed = x->as_bool();
        if (const Value* x = v.find("enabled")) s.enabled = x->as_bool();
        if (const Value* x = v.find("spawned")) s.spawned = x->as_bool();
        if (const Value* r = v.find("record"); r != nullptr && !parse_record(*r, s.record, why)) { error = key + ": " + why; ok = false; return; }
        const std::uint64_t stable = std::strtoull(key.substr(prefix.size()).c_str(), nullptr, 16);
        const bool home = !s.live && !s.destroyed;
        objects_[stable] = std::move(s);
        if (home) foreign(objects_[stable].owner, stable);
    });
    return ok;
}

core::Sha256 stable_state_hash(ecs::World& w) {
    std::vector<std::pair<std::uint64_t, ecs::Entity>> all;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<ecs::StableId>()}, {}, {}, {}, true});
    q.each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.get_read<ecs::StableId>();
        const auto es = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i) all.emplace_back(ids[i].value, es[i]);
    });
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    core::Sha256Stream h;
    for (const auto& [stable, e] : all) {
        EntityRecord r;
        std::string error;
        (void)capture_entity(w, e, r, error);
        std::sort(r.components.begin(), r.components.end(), [](const ComponentRecord& a, const ComponentRecord& b) { return a.type < b.type; });
        std::string text = std::to_string(stable) + (w.enabled(e) ? "+" : "-");
        for (const ComponentRecord& c : r.components) text += c.type + "=" + core::json::write(c.value) + ";";
        h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    }
    return h.finish();
}

}  // namespace jage::persist
