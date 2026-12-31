// The script ABI of persistence (manual 33): key-value stores, save records and slots, content releases, hosted servers.
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <span>

#include "jage/core/diagnostics.hpp"
#include "jage/persist/client_content.hpp"
#include "jage/persist/hosting.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/records.hpp"
#include "jage/persist/saves.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/session.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/service.hpp"
#include "jage/scripting/text_output.hpp"

namespace jage::persist {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

struct Stores {
    std::mutex mutex;
    std::map<std::uint64_t, std::shared_ptr<KvStore>> open;
    std::map<std::uint64_t, std::unique_ptr<SaveSystem>> saves;
    std::uint64_t next = 1;
};
Stores& stores() {
    static Stores s;
    return s;
}

KvStore* store_of(std::uint64_t h) {
    const auto it = stores().open.find(h);
    return it != stores().open.end() ? it->second.get() : nullptr;
}

std::uint32_t answer(const std::string& text, scripting::TextOutput out) {
    return out.copy(text);
}
std::uint32_t answer(const Value& v, scripting::TextOutput out) { return answer(core::json::write(v), out); }
Value failure(std::string_view why) { return Value(Object{{"ok", Value(false)}, {"error", Value(why)}}); }

bool parse(const char* text, std::uint32_t length, Value& out) {
    core::json::ParseError pe;
    return text != nullptr && core::json::parse(std::string_view(text, length), out, pe);
}

std::uint64_t kv_open(const char* path, std::uint32_t length) {
    auto s = std::make_shared<KvStore>();
    std::string error;
    if (path == nullptr || !s->open(std::string_view(path, length), error)) { core::emit(core::Severity::Error, "persist", "kv_open: " + error); return 0; }
    std::lock_guard lock(stores().mutex);
    const std::uint64_t h = stores().next++;
    stores().open[h] = std::move(s);
    return h;
}

void kv_close(std::uint64_t h) {
    std::lock_guard lock(stores().mutex);
    stores().saves.erase(h);
    stores().open.erase(h);
}

std::int64_t kv_get(scripting::TextOutput out, std::uint64_t h, const char* key, std::uint32_t kl) {
    std::lock_guard lock(stores().mutex);
    KvStore* s = store_of(h);
    std::string v;
    if (s == nullptr || key == nullptr || !s->get(std::string_view(key, kl), v)) return -1;
    const std::uint32_t length = answer(v, out);
    return length != std::numeric_limits<std::uint32_t>::max() ? std::int64_t{length} : -2;
}

std::int32_t kv_put(std::uint64_t h, const char* key, std::uint32_t kl, const char* value, std::uint32_t vl) {
    std::lock_guard lock(stores().mutex);
    KvStore* s = store_of(h);
    std::string error;
    if (s == nullptr || key == nullptr) return 0;
    if (!s->put(std::string_view(key, kl), std::string_view(value != nullptr ? value : "", vl), error)) { core::emit(core::Severity::Error, "persist", "kv_put: " + error); return 0; }
    return 1;
}

std::int32_t kv_erase(std::uint64_t h, const char* key, std::uint32_t kl) {
    std::lock_guard lock(stores().mutex);
    KvStore* s = store_of(h);
    std::string error;
    return s != nullptr && key != nullptr && s->erase(std::string_view(key, kl), error) ? 1 : 0;
}

std::int32_t kv_commit(std::uint64_t h, const std::uint32_t* ops, std::uint32_t count, const char* bytes, std::uint64_t length) {
    if (count != 0 && ops == nullptr) return 0;
    if (length != 0 && bytes == nullptr) return 0;
    KvBatch batch;
    std::uint64_t at = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t kind = ops[3 * std::size_t{i}], key_length = ops[3 * std::size_t{i} + 1], value_length = ops[3 * std::size_t{i} + 2];
        if ((kind != JAGE_KV_SET && kind != JAGE_KV_DELETE) || (kind == JAGE_KV_DELETE && value_length != 0)) return 0;
        if (std::uint64_t{key_length} + value_length > length - at) return 0;
        const std::string_view key(bytes + at, key_length);
        at += key_length;
        if (kind == JAGE_KV_SET) batch.put(key, std::string_view(bytes + at, value_length));
        else batch.erase(key);
        at += value_length;
    }
    if (at != length) return 0;
    std::lock_guard lock(stores().mutex);
    KvStore* s = store_of(h);
    if (s == nullptr) return 0;
    std::string error;
    if (!s->commit(batch, error)) { core::emit(core::Severity::Error, "persist", "kv_commit: " + error); return 0; }
    return 1;
}

std::uint32_t kv_keys(scripting::TextOutput out, std::uint64_t h, const char* prefix, std::uint32_t pl) {
    std::lock_guard lock(stores().mutex);
    KvStore* s = store_of(h);
    if (s == nullptr) return 0;
    std::string text;
    for (const std::string& k : s->keys(std::string_view(prefix != nullptr ? prefix : "", pl))) text += k + "\n";
    return answer(text, out);
}

std::uint32_t save_capture(scripting::TextOutput out, JageWorld* world, std::uint64_t entity) {
    if (world == nullptr) return 0;
    std::string text, error;
    if (!capture_text(scripting::world_of(world), ecs::Entity::from_id(entity), EntityRecord{}, text, error)) return 0;
    return answer(text, out);
}

std::int32_t save_apply(JageWorld* world, std::uint64_t entity, const char* text, std::uint32_t length) {
    if (world == nullptr || text == nullptr) return 0;
    EntityRecord r;
    std::string error;
    if (!parse_record_text(std::string_view(text, length), r, error)) { core::emit(core::Severity::Error, "persist", "save_apply: " + error); return 0; }
    MigrationReport report;
    if (!apply_record(scripting::world_of(world), ecs::Entity::from_id(entity), r, report)) { core::emit(core::Severity::Error, "persist", "save_apply: " + (report.issues.empty() ? std::string("does not load") : report.issues.front())); return 0; }
    return 1;
}

SlotId slot_of(const Value* v) {
    SlotId s;
    if (v == nullptr) return s;
    const std::string kind = v->find("kind") != nullptr ? v->find("kind")->as_string() : "manual";
    s.kind = kind == "autosave" ? SlotKind::Autosave : kind == "quicksave" ? SlotKind::Quicksave : SlotKind::Manual;
    if (const Value* i = v->find("index")) s.index = static_cast<std::uint32_t>(i->as_int());
    return s;
}

Value slot_json(const SlotInfo& i) {
    return Value(Object{{"kind", Value(i.slot.kind == SlotKind::Manual ? "manual" : i.slot.kind == SlotKind::Autosave ? "autosave" : "quicksave")}, {"index", Value(static_cast<std::int64_t>(i.slot.index))},
                        {"empty", Value(i.empty)}, {"saved", Value(i.saved_utc)}, {"playtime", Value(i.playtime)}, {"title", Value(i.title)}, {"detail", Value(i.detail)}, {"trigger", Value(i.trigger)},
                        {"build", Value(i.build)}, {"game_schema", Value(static_cast<std::int64_t>(i.game_schema))}, {"generation", Value(std::to_string(i.generation))}, {"bytes", Value(i.bytes)},
                        {"compatible", Value(i.compatible)}, {"backup", Value(i.backup)}});
}

SavePayload payload_of(const Value* v) {
    SavePayload p;
    if (v == nullptr) return p;
    if (const Value* g = v->find("game")) p.game = *g;
    if (const Value* t = v->find("title")) p.title = t->as_string();
    if (const Value* d = v->find("detail")) p.detail = d->as_string();
    if (const Value* list = v->find("entities"); list != nullptr && list->type() == core::json::Type::Array)
        for (const Value& e : list->as_array()) {
            EntityRecord r;
            std::string error;
            if (parse_record(e, r, error)) p.entities.push_back(std::move(r));
        }
    return p;
}

Value payload_json(const SavePayload& p) {
    Array entities;
    for (const EntityRecord& r : p.entities) entities.push_back(record_json(r));
    return Value(Object{{"game", p.game}, {"game_schema", Value(static_cast<std::int64_t>(p.game_schema))}, {"title", Value(p.title)}, {"detail", Value(p.detail)}, {"trigger", Value(p.trigger)}, {"playtime", Value(p.playtime)}, {"entities", Value(std::move(entities))}});
}

std::uint32_t save_request(scripting::TextOutput out, const char* text, std::uint32_t length) {
    Value req;
    if (!parse(text, length, req)) return answer(failure("the request is no JSON"), out);
    std::lock_guard lock(stores().mutex);
    const std::uint64_t h = req.find("store") != nullptr ? static_cast<std::uint64_t>(req.find("store")->as_int()) : 0;
    KvStore* store = store_of(h);
    if (store == nullptr) return answer(failure("no open store"), out);
    const std::string op = req.find("op") != nullptr ? req.find("op")->as_string() : std::string();
    auto& systems = stores().saves;
    if (op == "options" || !systems.contains(h)) {
        SaveOptions o;
        if (const Value* opt = req.find("options")) {
            if (const Value* x = opt->find("manual_slots")) o.manual_slots = static_cast<std::uint32_t>(x->as_int());
            if (const Value* x = opt->find("autosave_slots")) o.autosave_slots = static_cast<std::uint32_t>(x->as_int());
            if (const Value* x = opt->find("quicksave")) o.quicksave = x->as_bool();
            if (const Value* x = opt->find("game_schema")) o.game_schema = static_cast<std::uint32_t>(x->as_int());
            if (const Value* x = opt->find("autosave_interval")) o.autosave_interval = x->as_double();
            if (const Value* x = opt->find("platform_budget"); x != nullptr && x->as_bool()) {
                const platform::WriteBudget& b = platform::write_budget();
                o.budget = WriteBudget{b.max_writes_per_minute, b.max_bytes_per_minute, b.window_seconds, static_cast<double>(b.automatic_share), b.writes_per_commit};
            }
            if (const Value* x = opt->find("build")) o.build = x->as_string();
        }
        systems[h] = std::make_unique<SaveSystem>(*store, o);
        if (op == "options") return answer(Value(Object{{"ok", Value(true)}}), out);
    }
    SaveSystem& saves = *systems[h];
    const double now = static_cast<double>(platform::monotonic_ns()) / 1e9;
    std::string error;
    auto result = [&](SaveResult r) { return answer(Value(Object{{"ok", Value(r == SaveResult::Saved)}, {"result", Value(save_result_name(r))}, {"error", Value(error)}}), out); };
    if (op == "save") return result(saves.save(slot_of(req.find("slot")), payload_of(req.find("payload")), now, error));
    if (op == "quicksave") return result(saves.quicksave(payload_of(req.find("payload")), now, error));
    if (op == "autosave") {
        SavePayload p = payload_of(req.find("payload"));
        const std::string trigger = req.find("trigger") != nullptr ? req.find("trigger")->as_string() : "requested";
        return result(saves.autosave([p] { return std::optional<SavePayload>(p); }, trigger, now, error));
    }
    if (op == "load") {
        SavePayload p;
        SlotInfo info;
        MigrationReport report;
        if (!saves.load(slot_of(req.find("slot")), p, info, report, error)) return answer(failure(error), out);
        return answer(Value(Object{{"ok", Value(true)}, {"slot", slot_json(info)}, {"payload", payload_json(p)}, {"migrated", Value(static_cast<std::int64_t>(report.migrated))}}), out);
    }
    if (op == "list") {
        Array slots;
        for (const SlotInfo& i : saves.list()) slots.push_back(slot_json(i));
        return answer(Value(Object{{"ok", Value(true)}, {"slots", Value(std::move(slots))}}), out);
    }
    if (op == "remove") return answer(saves.remove(slot_of(req.find("slot")), error) ? Value(Object{{"ok", Value(true)}}) : failure(error), out);
    if (op == "guard") {
        const Value* end = req.find("end");
        if (end != nullptr) { saves.guard().end(static_cast<std::uint32_t>(end->as_int())); return answer(Value(Object{{"ok", Value(true)}}), out); }
        const std::uint32_t handle = saves.guard().begin(req.find("reason") != nullptr ? req.find("reason")->as_string() : "guarded");
        return answer(Value(Object{{"ok", Value(true)}, {"guard", Value(static_cast<std::int64_t>(handle))}}), out);
    }
    if (op == "tick") {
        saves.tick(now, req.find("playtime") != nullptr ? req.find("playtime")->as_double() : saves.playtime());
        return answer(Value(Object{{"ok", Value(true)}, {"queued", Value(saves.queued())}}), out);
    }
    return answer(failure("unknown op " + op), out);
}

bool host_world(JageWorld* world, const char* text, std::uint32_t length, std::string& error) {
    replication::Session* s = world != nullptr ? replication::session_of(scripting::world_of(world)) : nullptr;
    Value v;
    if (s == nullptr) error = "the world has no net session";
    else if (!parse(text, length, v)) error = "the settings are no JSON";
    else if (attach_hosted(*s, v, error)) return true;
    core::emit(core::Severity::Error, "persist", "the server is not hosted: " + error);
    return false;
}

std::uint32_t hosting_request(scripting::TextOutput out, JageWorld* world, const char* text, std::uint32_t length) {
    std::string error;
    if (world == nullptr) {  // a question alone: could a server be hosted with these settings
        Value v;
        if (!parse(text, length, v)) error = "the settings are no JSON";
        else if (check_hosted(v, error)) return answer(Value(Object{{"ok", Value(true)}}), out);
        core::emit(core::Severity::Error, "persist", "the server is not hosted: " + error);
        return answer(failure(error), out);
    }
    return answer(host_world(world, text, length, error) ? Value(Object{{"ok", Value(true)}}) : failure(error), out);
}

HostedServer* hosted_of(JageWorld* world, const char* call) {
    HostedServer* s = world != nullptr ? HostedServer::of(scripting::world_of(world)) : nullptr;
    std::string why;
    if (s == nullptr) why = "the world is no hosted server";
    else if (scripting::world_of(world).in_command_scope()) why = "called inside a system's chunk call";
    if (why.empty()) return s;
    core::emit(core::Severity::Error, "persist", std::string(call) + ": " + why);
    return nullptr;
}

// Each operation as three uint32 values (kind, key bytes, value bytes) and its bytes: what kv_commit takes, in one buffer.
std::uint64_t session_capture_world(JageWorld* world, std::uint64_t stored, void** data, std::uint64_t* capture) {
    if (data == nullptr || capture == nullptr) return 0;
    *data = nullptr;
    *capture = 0;
    HostedServer* s = hosted_of(world, "CaptureWorld");
    if (s == nullptr) return 0;
    KvBatch batch;
    std::string why;
    *capture = s->owner().capture_streamed(batch, stored, why);
    if (*capture == 0) { core::emit(core::Severity::Error, "persist", "CaptureWorld: " + why); return 0; }
    std::string bytes;
    for (const KvBatch::Op& op : batch.ops()) {
        const std::uint32_t head[3] = {static_cast<std::uint32_t>(op.put ? JAGE_KV_SET : JAGE_KV_DELETE), static_cast<std::uint32_t>(op.key.size()), static_cast<std::uint32_t>(op.value.size())};
        bytes.append(reinterpret_cast<const char*>(head), sizeof head);
        bytes += op.key;
        bytes += op.value;
    }
    const std::uint64_t n = scripting::owned_array(std::span<const char>(bytes), data);
    if (n != bytes.size()) *capture = 0;
    return n;
}

std::int32_t session_patch(JageWorld* world, const char* origin, std::uint32_t length) {
    HostedServer* s = hosted_of(world, "Patch");
    if (s == nullptr) return 0;
    std::string why;
    if (s->owner().patch_content(std::string_view(origin != nullptr ? origin : "", origin != nullptr ? length : 0), why)) return 1;
    core::emit(core::Severity::Error, "persist", "Patch: " + why);
    return 0;
}

std::int32_t session_hold_admission(JageWorld* world, std::uint64_t connection, const float* position) {
    HostedServer* s = hosted_of(world, "HoldAdmission");
    if (s == nullptr || position == nullptr) return 0;
    std::string why;
    const HostedServer::Ground at = s->hold_admission(ecs::Entity::from_id(connection), schema::Vec3{position[0], position[1], position[2]}, why);
    if (at == HostedServer::Ground::Refused) core::emit(core::Severity::Warning, "persist", "HoldAdmission: " + why);
    return at == HostedServer::Ground::Ready ? 1 : 0;
}

// The player's content release: status (with each chunk's release), check (the origin's newest, manifest only) and apply (fetched on its thread).
std::uint32_t updates_request(const char* text, std::uint32_t length, char* out, std::uint32_t capacity) {
    ClientContent* c = active_client_content();
    Value req;
    if (c == nullptr) return answer(failure("this run streams no built world"), scripting::TextOutput{out, capacity, nullptr});
    if (!parse(text, length, req) || req.find("op") == nullptr) return answer(failure("the request is no JSON with an op"), scripting::TextOutput{out, capacity, nullptr});
    const std::string op = req.find("op")->as_string();
    std::string error;
    if (op == "status") {
        Value v = c->status();
        v.as_object().emplace_back("ok", Value(true));
        return answer(v, scripting::TextOutput{out, capacity, nullptr});
    }
    if (op == "check") {
        if (c->busy()) return answer(failure("a fetch is in flight"), scripting::TextOutput{out, capacity, nullptr});
        if (c->options().origin.empty()) return answer(failure("this client names no content origin"), scripting::TextOutput{out, capacity, nullptr});
        UpdatePlan plan;
        if (!c->updater().check(c->options().origin, plan, error)) return answer(failure(error), scripting::TextOutput{out, capacity, nullptr});
        return answer(Value(Object{{"ok", Value(true)}, {"running", Value(c->running().sequence)}, {"available", Value(plan.sequence)}, {"up_to_date", Value(plan.up_to_date)},
                                   {"changed", Value(static_cast<std::uint64_t>(plan.changed.size() + plan.added.size() + plan.removed.size()))},
                                   {"fetch_packages", Value(static_cast<std::uint64_t>(plan.fetch.size()))}, {"fetch_bytes", Value(plan.fetch_bytes)}}), scripting::TextOutput{out, capacity, nullptr});
    }
    if (op == "apply") {
        if (!c->apply_newest(error)) return answer(failure(error), scripting::TextOutput{out, capacity, nullptr});
        return answer(Value(Object{{"ok", Value(true)}, {"state", Value(std::string(content_state_name(c->state())))}}), scripting::TextOutput{out, capacity, nullptr});
    }
    return answer(failure("unknown op " + op), scripting::TextOutput{out, capacity, nullptr});
}

void fill(JageApi& t) {
    t.kv_open = &kv_open;
    t.kv_close = &kv_close;
    t.kv_get = &scripting::TextCalls<&kv_get>::copy;
    t.kv_get_snapshot = &scripting::TextCalls<&kv_get>::snapshot;
    t.kv_put = &kv_put;
    t.kv_erase = &kv_erase;
    t.kv_commit = &kv_commit;
    t.kv_keys = &scripting::TextCalls<&kv_keys>::copy;
    t.kv_keys_snapshot = &scripting::TextCalls<&kv_keys>::snapshot;
    t.save_capture = &scripting::TextCalls<&save_capture>::copy;
    t.save_capture_snapshot = &scripting::TextCalls<&save_capture>::snapshot;
    t.save_apply = &save_apply;
    t.save_request = &scripting::TextCalls<&save_request>::copy;
    t.save_request_snapshot = &scripting::TextCalls<&save_request>::snapshot;
    t.updates_request = &updates_request;
    t.session_capture_world = &session_capture_world;
    t.session_hold_admission = &session_hold_admission;
    t.session_patch = &session_patch;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

JAGE_SCRIPT_SERVICE("hosting", "a server world becomes a hosted one with the settings of the request; without a world, whether they can be hosted (manual 33)", &hosting_request);

}  // namespace

std::shared_ptr<KvStore> open_store(std::uint64_t handle) {
    std::lock_guard lock(stores().mutex);
    const auto it = stores().open.find(handle);
    return it != stores().open.end() ? it->second : nullptr;
}

bool visit_saves(std::uint64_t store, const std::function<void(SaveSystem&)>& visit) {
    std::lock_guard lock(stores().mutex);
    const auto it = stores().saves.find(store);
    if (it == stores().saves.end()) return false;
    visit(*it->second);
    return true;
}

bool read_save_payload(std::string_view text, SavePayload& out) {
    Value root;
    core::json::ParseError error;
    if (!core::json::parse(text, root, error)) return false;
    const auto* payload = root.find("payload");
    const auto* entities = payload ? payload->find("entities") : nullptr;
    if (!entities || entities->type() != core::json::Type::Array) return false;
    out = payload_of(payload);
    return out.entities.size() == entities->as_array().size();
}

}  // namespace jage::persist
