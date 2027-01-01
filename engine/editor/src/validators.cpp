#include "jage/editor/validators.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor {
namespace {
struct Finding { std::string field, message, expected; };
struct Row {
    std::string value;
    std::vector<Finding> findings;
    std::uint64_t seen = 0;
};

void append(void* sink, const ValidationMessage& m) {
    auto& findings = static_cast<Row*>(sink)->findings;
    const auto read = [](const char* p, std::uint32_t n) -> std::string_view {
        if (!p || n == 0) return {};
        const std::string_view text(p, n);
        return core::valid_utf8(text) ? text : std::string_view{};
    };
    const auto field = read(m.field, m.field_bytes), message = read(m.message, m.message_bytes), expected = read(m.expected, m.expected_bytes);
    if (message.empty() || field.size() != m.field_bytes || expected.size() != m.expected_bytes)
        findings.push_back({{}, "Supply a non-empty message and valid UTF-8 for each issue.", {}});
    else findings.push_back({std::string(field), std::string(message), std::string(expected)});
}

struct ChunkState {
    std::uint64_t write = 0, enabled = 0, seen = 0;
};

struct Cache {
    std::unordered_map<std::uint64_t, ChunkState> chunks;
    std::unique_ptr<ecs::Query> query;
    std::uint64_t world = 0;
    std::unordered_map<std::uint64_t, Row> rows;
};

struct State final : CommandState {
    std::vector<Validator> unit;
    std::map<std::string_view, Cache> caches;
    std::vector<scene::SourcedIssue> issues;
    std::unordered_map<std::uint64_t, std::vector<std::size_t>> by_owner;
    std::unordered_map<std::uint64_t, std::string> children;
    std::map<std::pair<scene::LocalId, std::string>, std::vector<scene::Issue>> fields;
    const scene::Document* document = nullptr;
    std::uint64_t schema = 0, project = 0, revision = 0, prefabs = 0, serial = 0;
    bool current = false, running = false;
};

State& state_of(Session& s) {
    auto& held = s.command_state("editor.validators");
    if (!held) held = std::make_unique<State>();
    auto& state = static_cast<State&>(*held);
    const auto* d = s.active();
    const auto registration = schema::registration_revision();
    if (state.schema != registration || state.project != s.project_revision() || !d || state.document != d->doc.get()) {
        state.caches.clear();
        state.issues.clear();
        state.schema = registration;
        state.project = s.project_revision();
        state.document = d ? d->doc.get() : nullptr;
        state.current = false;
        state.fields.clear();
    }
    if (d && (state.revision != d->revision || state.prefabs != s.prefab_revision())) {
        state.fields.clear();
        state.revision = d->revision;
        state.prefabs = s.prefab_revision();
        state.current = false;
    }
    return state;
}

void check(State& state, const Validator& validator, EditMirror& mirror) {
    const auto* type = schema::find_type(validator.component);
    if (!type || !type->is_component || !validator.check) return;
    auto& cache = state.caches[validator.name];
    auto& world = *mirror.world();
    if (!cache.query || cache.world != world.id()) {
        ecs::QueryDesc desc;
        desc.present.push_back(type->hash);
        desc.include_disabled = true;
        cache.query = std::make_unique<ecs::Query>(world, std::move(desc));
        cache.world = world.id();
        cache.chunks.clear();
        cache.rows.reserve(cache.query->entity_count());
    }
    for (const auto& chunk : cache.query->chunks()) {
        const auto stable = chunk.get_read<ecs::StableId>();
        if (stable.empty()) continue;
        auto& stamps = cache.chunks[chunk.chunk_serial()];
        const auto write = chunk.write_stamp(type->hash), enabled = chunk.enabled_stamp();
        const bool changed = !stamps.seen || stamps.write != write || stamps.enabled != enabled;
        stamps = {write, enabled, state.serial};
        const auto* column = static_cast<const char*>(chunk.column_read(type->hash));
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            Row& row = cache.rows[stable[i].value];
            if (changed || !row.seen) {
                const char* data = column + static_cast<std::size_t>(i) * type->size;
                std::string buffer;
                if (!type->trivial) buffer = core::json::write_line(schema::to_json(*type, data));
                const std::string_view value = type->trivial ? std::string_view(data, type->size) : std::string_view(buffer);
                if (!row.seen || row.value != value) {
                    row.value.assign(value);
                    row.findings.clear();
                    validator.check(data, {&row, &append}, validator.context);
                }
            }
            row.seen = state.serial;
            if (row.findings.empty()) continue;
            const auto entity = chunk.entities()[i].id();
            const auto id = mirror.owner_of(entity);
            const auto* owner = state.document->find(id);
            if (!owner) continue;
            const bool child = mirror.entity(id).id() != entity;
            if (child && state.children.empty() && mirror.expanded()) {
                for (const auto local : mirror.expanded()->all())
                    state.children.emplace(mirror.entity(local).id(), mirror.expanded()->find(local)->name);
            }
            for (const auto& f : row.findings) {
                auto issue = scene::object_issue(owner->stable, {std::string(state.document->directory()), owner->name,
                                                 std::string(type->name), f.field, f.expected, f.message});
                if (child) issue.message = state.children[entity] + " - " + issue.message;
                else state.by_owner[owner->stable].push_back(state.issues.size());
                state.issues.push_back({std::move(issue), std::string(validator.name)});
            }
        }
    }
    std::erase_if(cache.chunks, [&](const auto& item) { return item.second.seen != state.serial; });
    std::erase_if(cache.rows, [&](const auto& item) { return item.second.seen != state.serial; });
}
}  // namespace

bool set_validators(Session& s, std::span<const Validator> table, std::uint64_t layout) {
    if (layout != kValidationLayout) return false;
    auto& state = state_of(s);
    if (state.running) return false;
    std::vector<Validator> next(table.begin(), table.end());
    std::sort(next.begin(), next.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    std::string_view previous;
    for (const auto& v : next) {
        if (!v.check || v.component.empty() || v.name.empty() || v.name == previous || validators.find(v.name) ||
            v.name == "schema" || v.name == "world" || v.name == "camera") return false;
        previous = v.name;
    }
    for (const auto& old : state.unit) state.caches.erase(old.name);
    state.unit = std::move(next);
    state.current = false;
    state.issues.clear();
    s.touch("change");
    return true;
}

std::span<const scene::SourcedIssue> validator_issues(Session& s) {
    auto& state = state_of(s);
    if (state.running) return {};
    if (state.current) return state.issues;
    state.issues.clear();
    state.by_owner.clear();
    state.children.clear();
    if (!state.document || (validators.all().empty() && state.unit.empty())) {
        state.current = true;
        return {};
    }
    auto& mirror = edit_mirror(s);
    std::string error;
    if (!mirror.sync(error) || !mirror.world()) {
        s.log(core::Severity::Error, "validation", error);
        return {};
    }
    state.running = true;
    ++state.serial;
    for (const auto& v : validators.all()) check(state, v, mirror);
    for (const auto& v : state.unit) check(state, v, mirror);
    state.running = false;
    state.current = true;
    return state.issues;
}

namespace {
std::string row_path(std::string_view path) {
    std::string result;
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '[') {
            const auto end = path.find_first_not_of("0123456789", i+1);
            if (end != std::string_view::npos && end > i+1 && path[end] == ']') {
                result += '.';
                result.append(path.substr(i+1, end-i-1));
                i = end;
                continue;
            }
        }
        result += path[i];
    }
    return result;
}
}  // namespace

FieldDiagnostics invalid_fields(Session& s, std::span<const scene::LocalId> ids, std::string_view component) {
    if (ids.empty() || s.playing() || !s.active()) return {};
    const auto results = validator_issues(s);
    auto& state = state_of(s);
    FieldDiagnostics diagnostics;
    const auto add = [&](const scene::Issue& i, std::string_view source) {
        std::string path = row_path(i.field);
        while (!path.empty()) {
            auto& text = diagnostics[path];
            if (!text.empty()) text += '\n';
            text += std::string(source) + " - " + i.message;
            const auto dot = path.rfind('.');
            if (dot == std::string::npos) break;
            path.resize(dot);
        }
    };
    const std::string name(component);
    for (const auto id : ids) {
        const auto* entity = state.document->find(id);
        if (!entity) continue;
        if (const auto it = entity->components.find(name); it != entity->components.end()) {
            auto [slot, added] = state.fields.try_emplace(std::make_pair(id, name));
            if (added) scene::validate_component(*state.document, entity, it->first, it->second, slot->second);
            for (const auto& i : slot->second) if (!i.unknown_field) add(i, "schema");
        }
        if (!results.empty()) if (const auto found = state.by_owner.find(entity->stable); found != state.by_owner.end()) {
            for (const auto i : found->second) if (results[i].issue.component == component) add(results[i].issue, results[i].source);
        }
    }
    return diagnostics;
}

std::string invalid_field(Session& s, std::span<const scene::LocalId> ids, std::string_view component, std::string_view path) {
    const auto fields = invalid_fields(s, ids, component);
    const auto it = fields.find(row_path(path));
    return it == fields.end() ? std::string{} : it->second;
}

}  // namespace jage::editor
