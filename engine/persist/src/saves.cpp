// The framework's save model on the key-value store: slots, ring, quicksave, guard, budget, last-good copy, conflicts (manual 33).
#include "jage/persist/saves.hpp"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdlib>

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/profiler.hpp"
#include "jage/schema/schema.hpp"

namespace jage::persist {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::int64_t unix_now() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

std::string_view kind_text(SlotKind k) { return k == SlotKind::Manual ? "manual" : k == SlotKind::Autosave ? "auto" : "quick"; }

}  // namespace

std::string SlotId::key() const { return "save/" + std::string(kind_text(kind)) + "/" + std::to_string(index); }
std::string SlotId::name() const { return std::string(kind == SlotKind::Manual ? "manual" : kind == SlotKind::Autosave ? "autosave" : "quicksave") + " " + std::to_string(index); }

std::string_view save_result_name(SaveResult r) noexcept {
    switch (r) {
        case SaveResult::Saved: return "saved";
        case SaveResult::Refused: return "refused";
        case SaveResult::Queued: return "queued";
        case SaveResult::Delayed: return "delayed";
        case SaveResult::Skipped: return "skipped";
        case SaveResult::Conflict: return "conflict";
        case SaveResult::Failed: return "failed";
    }
    return "failed";
}

void WriteMeter::trim(double now) const {
    while (!commits_.empty() && commits_.front().first <= now - budget_.window_seconds) commits_.pop_front();
}

std::uint64_t WriteMeter::writes_in_window(double now) const {
    trim(now);
    return commits_.size() * std::max<std::uint32_t>(1, budget_.writes_per_commit);
}

std::uint64_t WriteMeter::bytes_in_window(double now) const {
    trim(now);
    std::uint64_t n = 0;
    for (const auto& c : commits_) n += c.second;
    return n;
}

bool WriteMeter::allows(std::uint64_t bytes, bool automatic, double now) const {
    if (!budget_.limited()) return true;
    const double minutes = budget_.window_seconds / 60.0;
    const double share = automatic ? budget_.automatic_share : 1.0;
    if (budget_.writes_per_minute >= 0) {
        const double cap = budget_.writes_per_minute * minutes * share;
        if (static_cast<double>(writes_in_window(now) + std::max<std::uint32_t>(1, budget_.writes_per_commit)) > cap) return false;
    }
    if (budget_.bytes_per_minute >= 0) {
        const double cap = static_cast<double>(budget_.bytes_per_minute) * minutes * share;
        if (static_cast<double>(bytes_in_window(now) + bytes) > cap) return false;
    }
    return true;
}

void WriteMeter::record(std::uint64_t bytes, double now) {
    trim(now);
    commits_.emplace_back(now, bytes);
    total_writes_ += std::max<std::uint32_t>(1, budget_.writes_per_commit);
    total_bytes_ += bytes;
}

std::uint32_t SaveGuard::begin(std::string_view reason) {
    scopes_.emplace_back(next_, std::string(reason));
    return next_++;
}

void SaveGuard::end(std::uint32_t handle) {
    std::erase_if(scopes_, [&](const auto& s) { return s.first == handle; });
}

std::string SaveGuard::reason() const { return scopes_.empty() ? std::string() : scopes_.back().second; }

SaveSystem::SaveSystem(KvStore& store, SaveOptions options) : store_(store), options_(std::move(options)), meter_(options_.budget) {}

void SaveSystem::add_migration(std::uint32_t from, GameMigration step) {
    migrations_.emplace_back(from, std::move(step));
    std::sort(migrations_.begin(), migrations_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
}

std::string SaveSystem::encode(const SavePayload& p, std::uint32_t game_schema, const std::string& build, std::int64_t utc, std::uint64_t generation) {
    Array entities;
    for (const EntityRecord& r : p.entities) entities.push_back(record_json(r));
    Object o;
    o.emplace_back("format", Value("jage-slot"));
    o.emplace_back("version", Value(1));
    o.emplace_back("saved", Value(utc));
    o.emplace_back("generation", Value(std::to_string(generation)));
    o.emplace_back("playtime", Value(p.playtime));
    o.emplace_back("title", Value(p.title));
    o.emplace_back("detail", Value(p.detail));
    o.emplace_back("trigger", Value(p.trigger));
    o.emplace_back("build", Value(build));
    o.emplace_back("game_schema", Value(static_cast<std::int64_t>(game_schema)));
    o.emplace_back("game", p.game);
    o.emplace_back("entities", Value(std::move(entities)));
    return stored_json(Value(std::move(o)));
}

bool SaveSystem::decode(std::string_view bytes, SavePayload& out, SlotInfo& info, std::string& error) {
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(bytes, v, pe)) { error = "the save is no JSON: " + pe.message; return false; }
    const Value* f = v.find("format");
    if (f == nullptr || f->as_string() != "jage-slot") { error = "no save slot"; return false; }
    if (core::newer_format(v, "jage-slot", error)) return false;
    out = SavePayload{};
    if (const Value* x = v.find("saved")) info.saved_utc = x->as_int();
    if (const Value* x = v.find("generation")) info.generation = std::strtoull(x->as_string().c_str(), nullptr, 10);
    if (const Value* x = v.find("playtime")) out.playtime = info.playtime = x->as_double();
    if (const Value* x = v.find("title")) out.title = info.title = x->as_string();
    if (const Value* x = v.find("detail")) out.detail = info.detail = x->as_string();
    if (const Value* x = v.find("trigger")) out.trigger = info.trigger = x->as_string();
    if (const Value* x = v.find("build")) info.build = x->as_string();
    if (const Value* x = v.find("game_schema")) out.game_schema = info.game_schema = static_cast<std::uint32_t>(x->as_int());
    if (const Value* x = v.find("game")) out.game = *x;
    if (const Value* list = v.find("entities"); list != nullptr && list->type() == core::json::Type::Array)
        for (const Value& r : list->as_array()) {
            EntityRecord rec;
            if (!parse_record(r, rec, error)) return false;
            out.entities.push_back(std::move(rec));
        }
    info.empty = false;
    info.bytes = bytes.size();
    return true;
}

bool SaveSystem::migrate_game(SavePayload& p, std::uint32_t from, std::string& error) const {
    if (from > options_.game_schema) { error = "the game section was saved at schema " + std::to_string(from) + " by a newer build, this build has " + std::to_string(options_.game_schema); return false; }
    for (std::uint32_t v = from; v < options_.game_schema; ++v) {
        const auto it = std::find_if(migrations_.begin(), migrations_.end(), [&](const auto& m) { return m.first == v; });
        if (it == migrations_.end()) { error = "no migration of the game section from schema " + std::to_string(v); return false; }
        if (!it->second(p.game, error)) { error = "the game section's migration from schema " + std::to_string(v) + " failed: " + error; return false; }
    }
    p.game_schema = options_.game_schema;
    return true;
}

std::uint64_t SaveSystem::known_generation(SlotId slot) const {
    const std::string k = slot.key();
    for (const auto& [key, g] : generations_) if (key == k) return g;
    return 0;
}

bool SaveSystem::newer_slot(SlotId slot, std::string& why) const {
    std::string bytes;
    return store_.get(slot.key(), bytes) && core::newer_file("slot.json", bytes, why);
}

SaveResult SaveSystem::write(SlotId slot, const SavePayload& p, bool automatic, double now, std::string& error) {
    JAGE_PROFILE_ZONE("persist.save", "persist");
    const std::string key = slot.key();
    if (std::string why; newer_slot(slot, why)) { error = slot.name() + " stays as it is: " + why; return SaveResult::Refused; }
    std::string current;
    std::uint64_t stored = 0;
    bool current_reads = false;
    if (store_.get(key, current)) {
        SavePayload old;
        SlotInfo oi;
        std::string e;
        current_reads = decode(current, old, oi, e);
        stored = oi.generation;
    }
    // a damaged current counts after the last-good copy, so a writer that loaded that copy still sees a later write as a conflict
    if (std::string previous; !current_reads && store_.get(key + "/previous", previous)) {
        SavePayload old;
        SlotInfo oi;
        std::string e;
        if (decode(previous, old, oi, e)) stored = std::max(stored, oi.generation + 1);
    }
    const std::uint64_t known = known_generation(slot);
    if (known != 0 && stored != known) { error = slot.name() + " was written by another writer on this store since this one read it (generation " + std::to_string(stored) + ", this writer knew " + std::to_string(known) + ")"; return SaveResult::Conflict; }
    const std::uint64_t gen = stored + 1;
    KvBatch b;
    b.put(key, encode(p, options_.game_schema, options_.build, unix_now(), gen));
    // the last copy that reads stays beside the new one; a damaged current never replaces it
    if (current_reads) b.put(key + "/previous", current);
    if (!meter_.allows(b.bytes(), automatic, now)) return automatic ? SaveResult::Queued : SaveResult::Delayed;
    if (!store_.commit(b, error)) return SaveResult::Failed;
    meter_.record(b.bytes(), now);
    std::erase_if(generations_, [&](const auto& g) { return g.first == key; });
    generations_.emplace_back(key, gen);
    last_save_ = now;
    last_interval_ = playtime_;
    return SaveResult::Saved;
}

SaveResult SaveSystem::save(SlotId slot, const SavePayload& payload, double now, std::string& error) {
    if (slot.kind != SlotKind::Manual || slot.index >= options_.manual_slots) { error = "a manual save names a manual slot below " + std::to_string(options_.manual_slots); return SaveResult::Failed; }
    if (guard_.blocked()) { error = guard_.reason(); return SaveResult::Refused; }
    SavePayload p = payload;
    p.playtime = playtime_;
    return write(slot, p, false, now, error);
}

SaveResult SaveSystem::quicksave(const SavePayload& payload, double now, std::string& error) {
    if (!options_.quicksave) { error = "quicksave is off"; return SaveResult::Failed; }
    if (guard_.blocked()) { error = guard_.reason(); return SaveResult::Refused; }
    SavePayload p = payload;
    p.playtime = playtime_;
    p.trigger = "quicksave";
    return write(SlotId{SlotKind::Quicksave, 0}, p, false, now, error);
}

SaveResult SaveSystem::autosave(std::function<std::optional<SavePayload>()> source, std::string_view trigger, double now, std::string& error) {
    if (options_.autosave_slots == 0) { error = "no autosave slots"; return SaveResult::Skipped; }
    // the save at a suspension is the last chance before the process may end: it takes the player's whole budget
    const bool automatic = trigger != kSuspendTrigger;
    if (guard_.blocked() || !meter_.allows(0, automatic, now)) {
        pending_ = Pending{std::move(source), std::string(trigger)};
        return SaveResult::Queued;
    }
    std::optional<SavePayload> p = source();
    if (!p) return SaveResult::Skipped;
    p->trigger = std::string(trigger);
    p->playtime = playtime_;
    // the ring: an empty slot first, then the oldest
    SlotId pick{SlotKind::Autosave, 0};
    std::int64_t oldest = INT64_MAX;
    for (std::uint32_t i = 0; i < options_.autosave_slots; ++i) {
        // a slot of a newer engine is no slot of this ring
        if (std::string why; newer_slot(SlotId{SlotKind::Autosave, i}, why)) { if (pick.index == i) pick.index = i + 1; continue; }
        const SlotInfo si = info(SlotId{SlotKind::Autosave, i});
        if (si.empty) { pick.index = i; oldest = INT64_MIN; break; }
        if (si.saved_utc < oldest) { oldest = si.saved_utc; pick.index = i; }
    }
    if (pick.index >= options_.autosave_slots) { error = "every autosave slot was written by a newer engine"; return SaveResult::Refused; }
    generations_.erase(std::remove_if(generations_.begin(), generations_.end(), [&](const auto& g) { return g.first == pick.key(); }), generations_.end());
    const SaveResult r = write(pick, *p, automatic, now, error);
    if (r == SaveResult::Queued) pending_ = Pending{std::move(source), std::string(trigger)};
    return r;
}

void SaveSystem::tick(double now, double play_seconds) {
    playtime_ = play_seconds;
    std::string error;
    if (pending_ && !guard_.blocked() && meter_.allows(0, true, now)) {
        Pending p = std::move(*pending_);
        pending_.reset();
        (void)autosave(std::move(p.source), p.trigger, now, error);
        return;
    }
    if (options_.autosave_interval > 0 && interval_source_ && playtime_ - last_interval_ >= options_.autosave_interval && now - last_save_ >= options_.autosave_cooldown) {
        last_interval_ = playtime_;
        (void)autosave(interval_source_, "interval", now, error);
    }
}

bool SaveSystem::preview(SlotId slot, SavePayload& out, SlotInfo& info, MigrationReport& report, std::string& error) const {
    JAGE_PROFILE_ZONE("persist.load", "persist");
    const std::string key = slot.key();
    info = SlotInfo{};
    info.slot = slot;
    std::string bytes;
    if (!store_.get(key, bytes)) { error = slot.name() + " is empty"; return false; }
    auto attempt = [&](std::string_view b, std::string& why) {
        SavePayload p;
        SlotInfo si;
        si.slot = slot;
        if (!decode(b, p, si, why)) return false;
        if (!migrate_game(p, p.game_schema, why)) return false;
        for (EntityRecord& r : p.entities)
            if (!migrate_record(r, report)) { why = report.issues.empty() ? "a record does not migrate" : report.issues.back(); return false; }
        out = std::move(p);
        info = si;
        return true;
    };
    std::string why;
    if (!attempt(bytes, why)) {
        std::string previous, why2, newer;
        if (newer_slot(slot, newer) || !store_.get(key + "/previous", previous) || !attempt(previous, why2)) { error = slot.name() + ": " + why; return false; }
        info.backup = true;
    }
    return true;
}

bool SaveSystem::load(SlotId slot, SavePayload& out, SlotInfo& info, MigrationReport& report, std::string& error) {
    if (!preview(slot, out, info, report, error)) return false;
    const auto key = slot.key();
    std::erase_if(generations_, [&](const auto& g) { return g.first == key; });
    generations_.emplace_back(key, info.backup ? info.generation + 1 : info.generation);
    return true;
}

SlotInfo SaveSystem::info(SlotId slot) const {
    SlotInfo si;
    si.slot = slot;
    std::string bytes;
    if (!store_.get(slot.key(), bytes)) return si;
    SavePayload p;
    std::string error;
    if (!decode(bytes, p, si, error)) { si.empty = false; si.compatible = false; return si; }
    si.compatible = p.game_schema <= options_.game_schema;
    for (const EntityRecord& r : p.entities)
        for (const ComponentRecord& c : r.components)
            if (const schema::Type* t = schema::find_type(c.type); t == nullptr || c.version > t->version) si.compatible = false;
    si.backup = store_.contains(slot.key() + "/previous");
    return si;
}

std::vector<SlotInfo> SaveSystem::list() const {
    std::vector<SlotInfo> out;
    for (std::uint32_t i = 0; i < options_.manual_slots; ++i) out.push_back(info(SlotId{SlotKind::Manual, i}));
    for (std::uint32_t i = 0; i < options_.autosave_slots; ++i) out.push_back(info(SlotId{SlotKind::Autosave, i}));
    if (options_.quicksave) out.push_back(info(SlotId{SlotKind::Quicksave, 0}));
    return out;
}

bool SaveSystem::remove(SlotId slot, std::string& error) {
    KvBatch b;
    b.erase(slot.key());
    b.erase(slot.key() + "/previous");
    std::erase_if(generations_, [&](const auto& g) { return g.first == slot.key(); });
    return store_.commit(b, error);
}

bool SaveSystem::resolve_conflict(SlotId slot, bool keep_mine, const SavePayload* mine, double now, std::string& error) {
    if (!keep_mine) {
        SavePayload p;
        SlotInfo si;
        MigrationReport report;
        return load(slot, p, si, report, error);
    }
    if (mine == nullptr) { error = "keeping this writer's save needs its payload"; return false; }
    if (guard_.blocked()) { error = guard_.reason(); return false; }
    const auto known = known_generation(slot);
    std::erase_if(generations_, [&](const auto& g) { return g.first == slot.key(); });
    if (write(slot, *mine, false, now, error) == SaveResult::Saved) return true;
    if (known) generations_.emplace_back(slot.key(), known);
    return false;
}

}  // namespace jage::persist
