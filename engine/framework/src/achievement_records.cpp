#include "jage/framework/achievements.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/persist/kv.hpp"

#include <algorithm>
#include <cmath>

namespace jage::framework {
namespace {
using namespace jage::core::json;

std::string key(std::string_view user) {
    return user.empty() ? "unbound" : "user." + std::string(user);
}

bool fail(std::string_view error) {
    jage::core::emit(jage::core::Severity::Warning, "achievements", error);
    return false;
}

bool decode(const Value& value, AchievementState& row) {
    if (value.type() != Type::Array || value.as_array().size() != 5) return false;
    const auto& a = value.as_array();
    if (!a[0].is_number() || !std::isfinite(a[0].as_double()) || a[1].type() != Type::Int || a[1].as_int() < 0 ||
        a[2].type() != Type::Bool || a[3].type() != Type::Bool || a[4].type() != Type::Bool) return false;
    row = {a[0].as_double(), a[1].as_int(), a[2].as_bool(), a[3].as_bool(), a[4].as_bool()};
    return true;
}
}  // namespace

bool Achievements::read(std::string_view user, Record& record) {
    for (const auto& [id, d] : catalog_) {
        auto& row = record.rows[id];
        row.value = d.initial;
        if (!d.stat.empty()) row.value = std::clamp(catalog_.at(d.stat).initial, 0.0, static_cast<double>(d.target));
    }
    if (!storage_) return true;
    if (!storage_->is_open()) return fail("achievement store is closed");
    std::string text;
    if (!storage_->get(key(user), text)) return true;
    Value root;
    ParseError error;
    if (!parse(text, root, error)) return fail("invalid achievement record");
    const auto* rows = root.find("rows");
    const auto* changes = root.find("changes");
    if (!rows || rows->type() != Type::Object || !changes || changes->type() != Type::Array)
        return fail("missing achievement data");
    for (const auto& [id, value] : rows->as_object()) {
        if (!catalog_.contains(id)) { record.unknown.emplace_back(id, value); continue; }
        auto& row = record.rows[id];
        if (!decode(value, row)) return fail("invalid achievement state");
        const auto& d = catalog_.at(id);
        if (d.kind == Kind::Achievement)
            row.value = row.unlocked ? d.target : std::clamp(std::trunc(row.value), 0.0, static_cast<double>(d.target));
        else row.value = d.clamp(row.value);
    }
    for (const auto& entry : changes->as_array()) {
        if (entry.type() != Type::Array || entry.as_array().size() != 4) return fail("invalid achievement change");
        const auto& a = entry.as_array();
        if (a[0].type() != Type::Int || a[0].as_int() < 0 || a[0].as_int() > 3 || a[1].type() != Type::String ||
            !a[2].is_number() || !std::isfinite(a[2].as_double()) || a[3].type() != Type::Int || a[3].as_int() < 0)
            return fail("invalid achievement operation");
        Change c{static_cast<Op>(a[0].as_int()), a[1].as_string(), a[2].as_double(), a[3].as_int()};
        const auto it = catalog_.find(c.id);
        const bool achievement = c.op == Op::Progress || c.op == Op::Unlock;
        if (it == catalog_.end() || (it->second.kind == Kind::Achievement) != achievement) {
            fail("dropping a change for an absent catalog id: " + c.id);
            continue;
        }
        if (achievement) {
            const int target = it->second.target;
            if (c.op == Op::Progress && target == 0) continue;
            c.value = std::clamp(std::trunc(c.value), 0.0, static_cast<double>(target));
            if (c.value == target) c.op = Op::Unlock;
        }
        auto& row = record.rows[c.id];
        if (!user.empty() && backend_ == Backend::Steam && !row.local_only) {
            if (c.op == Op::Unlock) { row.unlocked = c.time; row.value = it->second.target; }
            if (!achievement) row.value = it->second.clamp(c.op == Op::Add ? row.value + c.value : c.value);
        }
        record.queue.push_back(std::move(c));
    }
    return true;
}

bool Achievements::write(std::string_view user, const Record& record, bool consume) {
    if (!storage_) return true;
    Object rows = record.unknown;
    Array changes;
    for (const auto& [id, row] : record.rows) {
        const auto& d = catalog_.at(id);
        const bool client_owned = backend_ == Backend::Steam && !user.empty() && !row.local_only;
        if (client_owned && (d.kind != Kind::Achievement || !d.target)) continue;
        rows.emplace_back(id, Array{row.value, client_owned ? std::int64_t{} : row.unlocked, row.local_only, row.accepted, row.resent});
    }
    for (const auto& c : record.queue)
        changes.emplace_back(Array{static_cast<int>(c.op), c.id, c.value, c.time});
    jage::persist::KvBatch batch;
    batch.put(key(user), write_line(Object{{"rows", std::move(rows)}, {"changes", std::move(changes)}}));
    if (consume) batch.erase("unbound");
    std::string error;
    return storage_->commit(batch, error) || fail(error);
}

bool Achievements::save() {
    if (!valid_) return false;
    if (!dirty_) return true;
    if (!write(user_, record_, false)) return false;
    urgent_ = dirty_ = false;
    saved_ = elapsed_;
    return true;
}
}  // namespace jage::framework
