// Inspector attributes (manual 14, "Inspector attributes"): layout, conditions, buttons, windows and their commands.
#include "inspector_attributes.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>

#include "jage/editor/validators.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constinit thread_local const InspectorTarget* t_target = nullptr;

// "group:Stats,tab:Tabs/Combat" or "group=Stats": one place
InspectorPlace place_of(std::string_view kind, std::string_view value) {
    InspectorPlace p;
    p.kind = std::string(kind);
    if (kind == "tab") {
        const std::size_t slash = value.find('/');
        p.name = std::string(value.substr(0, slash));
        p.tab = slash == std::string_view::npos ? std::string() : std::string(value.substr(slash + 1));
    } else {
        p.name = std::string(value);
    }
    return p;
}

bool container(std::string_view key) { return key == "group" || key == "foldout" || key == "tab" || key == "row"; }

// A value as a condition compares it: an enum by its name, a bool as true or false, a number as its shortest text.
std::string value_text(const Value& v) {
    switch (v.type()) {
    case core::json::Type::String: return v.as_string();
    case core::json::Type::Bool: return v.as_bool() ? "true" : "false";
    case core::json::Type::Null: return "";
    default: return v.is_number() ? core::json::shortest_number(v.as_double()) : core::json::write_line(v);
    }
}
bool truthy(const Value& v) {
    switch (v.type()) {
    case core::json::Type::Null: return false;
    case core::json::Type::Bool: return v.as_bool();
    case core::json::Type::String: return !v.as_string().empty();
    case core::json::Type::Array: return !v.as_array().empty();
    default: return v.is_number() ? v.as_double() != 0 : true;
    }
}

// A value of the type in memory: the defaults, then the JSON read over them.
class Instance {
public:
    explicit Instance(const schema::Type& t) : t_(t), raw_(std::make_unique<std::byte[]>(t.size + t.align)) {
        void* p = raw_.get();
        std::size_t space = t.size + t.align;
        data_ = std::align(std::max<std::size_t>(t.align, 1), t.size, p, space);
        if (t.copy != nullptr && t.defaults != nullptr) t.copy(data_, t.defaults);
        else if (t.defaults != nullptr) std::memcpy(data_, t.defaults, t.size);
        else std::memset(data_, 0, t.size);
    }
    ~Instance() { if (t_.destroy != nullptr && !leaked_) t_.destroy(data_); }
    void leak() noexcept { leaked_ = true; }  // its type changed or another thread ends with it: the value is never destroyed
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;
    [[nodiscard]] bool read(const Value& value, std::string& error) {
        std::vector<schema::Issue> issues;
        if (schema::from_json(t_, value, data_, issues, scene::scene_ref_codec())) return true;
        for (const schema::Issue& i : issues) if (i.error) { error = std::string(t_.name) + "." + i.field + ": " + i.message; break; }
        return false;
    }
    [[nodiscard]] void* data() const noexcept { return data_; }
    [[nodiscard]] Value json() const { return schema::to_json(t_, data_, scene::scene_ref_codec()); }

private:
    const schema::Type& t_;
    std::unique_ptr<std::byte[]> raw_;
    void* data_ = nullptr;
    bool leaked_ = false;
};

constexpr std::int32_t kSlow = -3;                 // a method over its budget: not asked again until its code changes
constexpr std::int32_t kAway = -4;                 // a method whose call was left to itself: not asked again until it comes back
constexpr std::int64_t kConditionBudgetNs = 50'000'000;     // a call that computes longer than this is reported once and asked no more
constexpr std::int64_t kConditionAbandonNs = 1'000'000'000; // a call away for this long is left to itself until it comes back
constexpr int kConditionWaitMs = 250;                       // what a caller that waits gives the worker

std::string method_key(std::string_view type, std::string_view method) { return std::string(type) + "." + std::string(method); }

std::string unanswered(std::int32_t answer) {
    if (answer == scripting::kInspectorMethodMissing) return "the game's code is not loaded";
    if (answer == kSlow) return "runs too long, asked no more until its code changes";
    if (answer == kAway) return "has not come back, asked again when it does";
    return "threw; the console holds its exception";
}

}  // namespace

// One method call on a copy of the value, made on the frame thread and handed to the worker.
struct ConditionJob {
    std::string key, type, method;
    std::unique_ptr<Instance> value;
    std::uint64_t revision = 0, generation = 0;
    std::uint64_t asked = 0;  // the session's version when a field last asked; the frame thread's own
    std::int32_t answer = 0;
    std::int64_t cpu_ns = 0;  // what the call computed, not what its thread was held up for
    bool left = false;        // left to itself while it ran
};
// The worker's queue and the frame thread's answers. The worker touches only the queue, `running` and `finished`.
struct InspectorConditions {
    std::mutex mutex;
    std::condition_variable done;
    std::deque<std::shared_ptr<ConditionJob>> queue;
    std::vector<std::shared_ptr<ConditionJob>> finished;
    std::shared_ptr<ConditionJob> running;
    std::int64_t running_since = 0;
    std::uint64_t epoch = 0;  // a worker of another epoch was left to itself
    bool worker = false;
    std::map<std::string, std::int32_t> answers;  // by type, method and value hash
    std::map<std::string, std::int32_t> last;     // the last answer per type and method, shown while a new one is computed
    std::set<std::string> in_flight, slow, away, warned;
    std::uint64_t generation = 0;
};

namespace {

InspectorConditions& conditions(Session& s) {
    if (s.inspector_condition_state == nullptr) s.inspector_condition_state = std::make_shared<InspectorConditions>();
    InspectorConditions& c = *s.inspector_condition_state;
    const std::uint64_t g = scripting::inspector_methods_generation();
    if (g != c.generation) {
        // a load, unload or reload: every answer may have changed
        c.generation = g;
        c.answers.clear();
        c.last.clear();
        c.slow.clear();
        c.away.clear();
    }
    return c;
}

// A value a drag has left behind is asked for no more; rows of one build, such as a list's, have one version and keep their calls.
void drop_older_calls(InspectorConditions& c, const ConditionJob& newer, std::vector<std::shared_ptr<ConditionJob>>& dropped) {
    std::erase_if(c.queue, [&](const std::shared_ptr<ConditionJob>& q) {
        if (q->type != newer.type || q->method != newer.method || q->asked == newer.asked) return false;
        c.in_flight.erase(q->key);
        if (q->revision != newer.revision) q->value->leak();  // the type changed under it: its bytes have another layout now
        dropped.push_back(q);
        return true;
    });
}

void worker_loop(std::shared_ptr<InspectorConditions> c, std::uint64_t epoch) {
    platform::set_current_thread_name("jage-inspector-conditions");
    JAGE_PROFILE_ZONE("editor.inspector.conditions", "editor");
    for (;;) {
        std::shared_ptr<ConditionJob> job;
        {
            const std::lock_guard lock(c->mutex);
            if (epoch != c->epoch) return;
            if (c->queue.empty()) { c->worker = false; c->done.notify_all(); return; }
            job = c->queue.front();
            c->queue.pop_front();
            c->running = job;
            c->running_since = platform::monotonic_ns();
        }
        const std::int64_t t0 = platform::thread_cpu_ns();
        job->answer = scripting::call_inspector_method(job->type, job->method, job->value->data());
        job->cpu_ns = platform::thread_cpu_ns() - t0;
        {
            const std::lock_guard lock(c->mutex);
            const bool left = job->left;
            if (left) job->value->leak();
            else c->running = nullptr;
            c->finished.push_back(std::move(job));
            if (left) return;  // another worker has the queue
        }
        c->done.notify_all();
    }
}

// 1 or 0 for an answered condition; -1 without an answer, with `reason` when none is coming
int condition_holds(Session& s, const schema::Type& t, std::string_view cond, const Value& value, std::uint64_t hash, std::string& reason) {
    if (cond == "play") return s.playing() ? 1 : 0;
    if (cond.size() > 2 && cond.ends_with("()")) {
        const std::string method(cond.substr(0, cond.size() - 2));
        InspectorConditions& c = conditions(s);
        const std::string mk = method_key(t.name, method);
        const std::string key = mk + "\n" + std::to_string(hash);
        if (c.slow.contains(mk) || c.away.contains(mk)) { reason = method + "(): " + unanswered(c.slow.contains(mk) ? kSlow : kAway); return -1; }
        if (const auto it = c.answers.find(key); it != c.answers.end()) {
            if (it->second >= 0) return it->second > 0 ? 1 : 0;
            reason = method + "(): " + unanswered(it->second);
            return -1;
        }
        if (!s.project_code_open()) { reason = method + "() is not evaluated for a caller without project code"; return -1; }
        if (!c.in_flight.contains(key)) {
            auto job = std::make_shared<ConditionJob>();
            job->key = key;
            job->type = std::string(t.name);
            job->method = method;
            job->value = std::make_unique<Instance>(t);
            job->revision = schema::registration_revision();
            job->generation = c.generation;
            job->asked = s.version();
            std::string error;
            if (!job->value->read(value, error)) { reason = method + "(): " + error; return -1; }
            std::vector<std::shared_ptr<ConditionJob>> dropped;  // freed after the lock
            const std::lock_guard lock(c.mutex);
            drop_older_calls(c, *job, dropped);
            c.in_flight.insert(key);
            c.queue.push_back(std::move(job));
        } else {
            const std::lock_guard lock(c.mutex);
            for (const std::shared_ptr<ConditionJob>& q : c.queue)
                if (q->key == key) q->asked = s.version();
        }
        if (const auto it = c.last.find(mk); it != c.last.end()) return it->second > 0 ? 1 : 0;
        return -1;
    }
    const std::size_t eq = cond.find('=');
    const Value* v = value.find(std::string(cond.substr(0, eq)));
    if (eq == std::string_view::npos) return v != nullptr && truthy(*v) ? 1 : 0;
    const std::string now = v != nullptr ? value_text(*v) : std::string();
    std::string_view rest = cond.substr(eq + 1);
    while (!rest.empty()) {
        const std::size_t bar = rest.find('|');
        if (rest.substr(0, bar) == now) return 1;
        rest = bar == std::string_view::npos ? std::string_view{} : rest.substr(bar + 1);
    }
    return 0;
}

// "a.b.2" inside a JSON value: objects by key, arrays by index
bool set_path(Value& root, std::string_view path, const Value& v) {
    Value* at = &root;
    while (!path.empty()) {
        const std::size_t dot = path.find('.');
        const std::string part(path.substr(0, dot));
        path = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
        if (at->type() == core::json::Type::Array) {
            const std::size_t i = static_cast<std::size_t>(std::strtoull(part.c_str(), nullptr, 10));
            if (i >= at->as_array().size()) return false;
            at = &at->as_array()[i];
            continue;
        }
        if (at->type() != core::json::Type::Object) *at = Value(Object{});
        Value* next = at->find(part);
        if (next == nullptr) { at->as_object().emplace_back(part, Value()); next = &at->as_object().back().second; }
        at = next;
    }
    *at = v;
    return true;
}

const schema::Type* window_type(std::string_view name, std::string& error) {
    const schema::Type* t = schema::find_type(name);
    if (t == nullptr || inspector_layout(*t).window.empty()) { error = "no attribute window type " + std::string(name); return nullptr; }
    return t;
}

}  // namespace

bool has_inspector_attributes(const schema::Type& t) {
    if (!t.inspector.empty()) return true;
    return std::any_of(t.fields.begin(), t.fields.end(), [](const schema::Field& f) { return !f.inspector.empty(); });
}

InspectorLayout inspector_layout(const schema::Type& t) {
    InspectorLayout out;
    std::vector<std::pair<InspectorEntry, std::size_t>> ranked;
    for (const schema::Field& f : t.fields) {
        if (f.hidden) continue;
        InspectorEntry e;
        e.field = &f;
        e.read_only = f.read_only;
        if (!f.group.empty()) e.place.push_back(InspectorPlace{"group", readable_label(f.group), {}});
        if (!f.shown_when.empty()) e.conditions.emplace_back("show_if", std::string(f.shown_when));
        for (const schema::InspectorItem& item : schema::inspector_items(f.inspector)) {
            if (!schema::inspector_item_issue(t, &f, item).empty()) continue;
            const std::string_view k = item.key;
            const std::string v(item.value);
            if (container(k)) e.place.push_back(place_of(k, item.value));
            else if (k == "order") e.order = static_cast<std::int32_t>(std::strtol(v.c_str(), nullptr, 10));
            else if (k == "label") e.field_label = v;
            else if (k == "hide_label") e.hide_label = true;
            else if (k == "title") e.title = v;
            else if (k == "read_only") e.read_only = true;
            else if (k == "table") e.table = true;
            else if (k == "info" || k == "warning" || k == "error") e.notes.emplace_back(std::string(k), v);
            else if (k == "picker") e.picker = v;
            else if (k == "bit_foldouts") {
                std::string_view rest = item.value;
                while (!rest.empty()) {
                    const std::size_t bar = rest.find('|');
                    const std::string_view entry = rest.substr(0, bar);
                    rest = bar == std::string_view::npos ? std::string_view{} : rest.substr(bar + 1);
                    const std::size_t colon = entry.find(':');
                    e.bit_foldouts.emplace_back(std::string(entry.substr(0, colon)), static_cast<std::uint32_t>(std::strtoul(std::string(entry.substr(colon + 1)).c_str(), nullptr, 10)));
                }
            }
            else e.conditions.emplace_back(std::string(k), v);
        }
        ranked.emplace_back(std::move(e), ranked.size());
    }
    for (const schema::InspectorItem& item : schema::inspector_items(t.inspector)) {
        if (!schema::inspector_item_issue(t, nullptr, item).empty()) continue;
        if (item.key == "window") { out.window = std::string(item.value); continue; }
        InspectorEntry e;
        std::string_view rest = item.value;
        const std::size_t bar = rest.find('|');
        e.method = std::string(rest.substr(0, bar));
        rest = bar == std::string_view::npos ? std::string_view{} : rest.substr(bar + 1);
        const std::size_t bar2 = rest.find('|');
        e.label = std::string(rest.substr(0, bar2));
        if (e.label.empty()) e.label = readable_label(e.method);
        rest = bar2 == std::string_view::npos ? std::string_view{} : rest.substr(bar2 + 1);
        while (!rest.empty()) {
            const std::size_t comma = rest.find(',');
            const std::string_view p = rest.substr(0, comma);
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            const std::size_t colon = p.find(':');
            e.place.push_back(place_of(p.substr(0, colon), colon == std::string_view::npos ? std::string_view{} : p.substr(colon + 1)));
        }
        ranked.emplace_back(std::move(e), ranked.size());
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first.order < b.first.order; });
    for (auto& [e, i] : ranked) out.entries.push_back(std::move(e));
    return out;
}

bool bit_foldout(const InspectorLayout& layout, std::string_view foldout, const schema::Field*& field, std::uint32_t& bit) {
    for (const InspectorEntry& e : layout.entries)
        for (const auto& [name, mask] : e.bit_foldouts)
            if (name == foldout && e.field != nullptr) { field = e.field; bit = mask; return true; }
    return false;
}

std::uint64_t condition_value_hash(const Value& value) { return core::fnv1a64(core::json::write_line(value)); }

ConditionState evaluate_conditions(Session& s, const schema::Type& t, const InspectorEntry& e, const Value& value, std::uint64_t value_hash) {
    ConditionState st;
    for (const auto& [kind, cond] : e.conditions) {
        std::string reason;
        const int holds = condition_holds(s, t, cond, value, value_hash, reason);
        if (holds < 0) {
            // no answer: the field stays as it would without the condition, and says why when none is coming
            st.pending = st.pending || reason.empty();
            if (!reason.empty()) st.reason = reason;
            continue;
        }
        if (kind == "show_if" && holds == 0) st.visible = false;
        if (kind == "hide_if" && holds == 1) st.visible = false;
        if (kind == "enable_if" && holds == 0) st.enabled = false;
        if (kind == "disable_if" && holds == 1) st.enabled = false;
    }
    return st;
}

bool collect_method_conditions(Session& s) {
    if (s.inspector_condition_state == nullptr) return false;
    InspectorConditions& c = conditions(s);
    std::vector<std::shared_ptr<ConditionJob>> finished;
    bool changed = false;
    {
        const std::lock_guard lock(c.mutex);
        finished.swap(c.finished);
        if (c.running != nullptr && platform::monotonic_ns() - c.running_since > kConditionAbandonNs) {
            // a call that does not come back: its worker is left to itself and never joined, the method is asked no more
            const std::string mk = method_key(c.running->type, c.running->method);
            if (c.warned.insert(mk).second)
                core::emit(core::Severity::Warning, "inspector", mk + "() has not answered for over a second and is left to itself; the inspector asks it no more until it comes back or its code changes");
            c.away.insert(mk);
            c.running->left = true;
            c.in_flight.erase(c.running->key);
            c.running = nullptr;
            ++c.epoch;
            c.worker = false;
            changed = true;
        }
    }
    const std::uint64_t revision = schema::registration_revision();
    for (std::shared_ptr<ConditionJob>& job : finished) {
        if (!job->left) c.in_flight.erase(job->key);
        if (job->revision != revision) job->value->leak();  // the type changed under it: its bytes have another layout now
        if (job->generation != c.generation) continue;      // code loaded or unloaded since: the answer is stale
        const std::string mk = method_key(job->type, job->method);
        c.away.erase(mk);
        c.answers[job->key] = job->answer;
        if (job->answer >= 0) c.last[mk] = job->answer;
        if (job->cpu_ns > kConditionBudgetNs) {
            c.slow.insert(mk);
            if (c.warned.insert(mk).second)
                core::emit(core::Severity::Warning, "inspector", mk + "() computed for " + std::to_string(job->cpu_ns / 1'000'000) + " ms; a condition answers within 50 ms, the inspector asks it no more until its code changes");
        }
        changed = true;
    }
    if (c.answers.size() > 4096) c.answers.clear();
    if (changed) s.touch("inspector");
    return changed;
}

void run_method_conditions(Session& s, bool wait) {
    InspectorConditions& c = conditions(s);
    (void)collect_method_conditions(s);
    if (!s.project_code_open()) return;
    std::unique_lock lock(c.mutex);
    if (!c.queue.empty() && !c.worker) {
        struct Start {
            decltype(s.inspector_condition_state) state;
            std::uint64_t epoch;
        };
        auto start = std::make_unique<Start>(Start{s.inspector_condition_state, c.epoch});
        platform::ThreadHandle worker;
        c.worker = platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, [](void* given) {
            const std::unique_ptr<Start> own(static_cast<Start*>(given));
            worker_loop(own->state, own->epoch);
        }, start.get(), worker);
        if (c.worker) (void)start.release();
        platform::detach_thread(worker);  // never joined: a call that hangs holds no one up
    }
    if (!wait) return;
    // a caller that waits holds its thread at most kConditionWaitMs; what is still running answers pending
    (void)c.done.wait_for(lock, std::chrono::milliseconds(kConditionWaitMs), [&] { return c.queue.empty() && c.running == nullptr; });
    lock.unlock();
    (void)collect_method_conditions(s);
}

bool invoke_inspector_method(const schema::Type& t, std::string_view method, const Value& value, Value& out, std::string& error) {
    Instance inst(t);
    if (!inst.read(value, error)) return false;
    const std::int32_t r = scripting::call_inspector_method(t.name, method, inst.data());
    if (r == scripting::kInspectorMethodMissing) {
        error = std::string(t.name) + "." + std::string(method) + " is not loaded: the game's code registers it when it loads (play mode)";
        return false;
    }
    if (r == scripting::kInspectorMethodRefused) {
        error = std::string(t.name) + "." + std::string(method) + " is project code; this MCP server was started with --no-code";
        return false;
    }
    if (r < 0) {
        error = std::string(t.name) + "." + std::string(method) + " threw; the console holds its exception";
        return false;
    }
    out = inst.json();
    return true;
}

InspectorTargetScope::InspectorTargetScope(InspectorTarget target) : own_(std::move(target)), saved_(std::exchange(t_target, &own_)) {}
InspectorTargetScope::~InspectorTargetScope() { t_target = saved_; }
const InspectorTarget& inspector_target() {
    static const InspectorTarget none;
    return t_target != nullptr ? *t_target : none;
}

std::vector<std::pair<std::string, std::string>> inspector_windows() {
    std::vector<std::pair<std::string, std::string>> out;
    for (const schema::Type* t : schema::types()) {
        if (t->inspector.find("window=") == std::string_view::npos) continue;
        const InspectorLayout l = inspector_layout(*t);
        if (!l.window.empty()) out.emplace_back("window:" + std::string(t->name), l.window);
    }
    return out;
}

Value inspector_window_value(Session& s, const schema::Type& t) {
    const auto it = s.inspector_window_values.find(std::string(t.name));
    if (it != s.inspector_window_values.end()) return it->second;
    return t.defaults != nullptr ? schema::to_json(t, t.defaults, scene::scene_ref_codec()) : Value(Object{});
}

namespace {

// the rows of one type's inspector on a value: what the panel shows, as data
Value layout_rows(Session& s, const schema::Type& t, const Value& value, scene::LocalId owner = {}) {
    const InspectorLayout l = inspector_layout(t);
    const auto errors = owner.valid() ? invalid_fields(s, {&owner, 1}, t.name) : FieldDiagnostics{};
    const std::uint64_t hash = condition_value_hash(value);
    Array rows;
    for (const InspectorEntry& e : l.entries) {
        Object o;
        o.emplace_back("kind", Value(e.field == nullptr ? "button" : e.bit_foldouts.empty() ? "field" : "bit_foldouts"));
        o.emplace_back("name", Value(e.field != nullptr ? std::string(e.field->name) : e.method));
        o.emplace_back("label", Value(e.field != nullptr ? (e.field_label.empty() ? readable_label(e.field->name) : e.field_label) : e.label));
        Array place;
        bool in_view = true;
        for (const InspectorPlace& p : e.place) {
            place.emplace_back(p.kind + ":" + p.name + (p.tab.empty() ? "" : "/" + p.tab));
            if (p.kind == "foldout" && std::find(s.folded_components.begin(), s.folded_components.end(), std::string(t.name) + "/" + p.name) != s.folded_components.end()) in_view = false;
            if (p.kind == "tab") {
                const auto it = s.inspector_tabs.find(std::string(t.name) + "/" + p.name);
                std::string first;
                for (const InspectorEntry& other : l.entries)
                    for (const InspectorPlace& q : other.place) if (first.empty() && q.kind == "tab" && q.name == p.name) first = q.tab;
                bool stored = false;
                if (it != s.inspector_tabs.end())
                    for (const InspectorEntry& other : l.entries)
                        for (const InspectorPlace& q : other.place) stored = stored || (q.kind == "tab" && q.name == p.name && q.tab == it->second);
                const std::string active = stored ? it->second : first;
                if (active != p.tab) in_view = false;
            }
        }
        o.emplace_back("place", Value(std::move(place)));
        const ConditionState st = evaluate_conditions(s, t, e, value, hash);
        o.emplace_back("visible", Value(st.visible));
        o.emplace_back("enabled", Value(st.enabled && !e.read_only));
        o.emplace_back("pending", Value(st.pending));
        if (!st.reason.empty()) o.emplace_back("condition", Value(st.reason));
        o.emplace_back("in_view", Value(in_view));
        if (owner.valid() && e.field) {
            const auto it = errors.find(e.field->name);
            o.emplace_back("invalid", Value(it != errors.end()));
            if (it != errors.end()) o.emplace_back("diagnostic", Value(it->second));
        }
        if (!e.title.empty()) o.emplace_back("title", Value(e.title));
        if (e.table) o.emplace_back("table", Value(true));
        Array notes;
        for (const auto& [kind, text] : e.notes) notes.emplace_back(kind + ": " + text);
        if (!notes.empty()) o.emplace_back("notes", Value(std::move(notes)));
        if (e.field == nullptr) o.emplace_back("loaded", Value(scripting::has_inspector_method(t.name, e.method)));
        if (!e.picker.empty()) o.emplace_back("picker", Value(e.picker));
        if (!e.bit_foldouts.empty()) {
            // each foldout with its bit and whether the value holds it: the header checks the Inspector draws
            const Value* held = value.find(std::string(e.field->name));
            const std::uint64_t bits = held != nullptr && held->is_number() ? static_cast<std::uint64_t>(held->as_double()) : 0;
            Array folds;
            for (const auto& [name, mask] : e.bit_foldouts)
                folds.emplace_back(Value(Object{{"name", Value(name)}, {"bit", Value(static_cast<std::int64_t>(mask))}, {"on", Value((bits & mask) != 0)}}));
            o.emplace_back("foldouts", Value(std::move(folds)));
        }
        rows.emplace_back(std::move(o));
    }
    return Value(std::move(rows));
}

const scene::Entity* entity_of(Session& s, const std::string& id, std::string& error) {
    const OpenDocument* d = s.active();
    const scene::Entity* e = d != nullptr ? d->doc->find(scene::LocalId::parse(id)) : nullptr;
    if (e == nullptr) error = "no entity " + id + " in the active scene";
    return e;
}

CommandResult inspector_layout_command(Session& s, const CommandArgs& a) {
    std::string error;
    const std::string window = a.str("window");
    const std::string type_name = a.str("type");
    Object o;
    if (!window.empty()) {
        const schema::Type* t = window_type(window, error);
        if (t == nullptr) return CommandResult::fail(error);
        const Value value = inspector_window_value(s, *t);
        (void)layout_rows(s, *t, value);
        run_method_conditions(s, true);
        o.emplace_back("window", Value(window));
        o.emplace_back("title", Value(inspector_layout(*t).window));
        o.emplace_back("rows", layout_rows(s, *t, value));
        return CommandResult::success(Value(std::move(o)));
    }
    const std::string id = a.str("id");
    const scene::Entity* e = entity_of(s, id, error);
    if (e == nullptr) return CommandResult::fail(error);
    Object components;
    std::map<std::string, Value> expanded;
    if (e->prefab) expanded = prefab_effective_root_components(s, *e);
    for (const auto& [type, value] : e->prefab ? expanded : e->components) {
        if (!type_name.empty() && type != type_name) continue;
        const schema::Type* t = schema::find_type(type);
        if (t == nullptr) continue;
        (void)layout_rows(s, *t, value);
        run_method_conditions(s, true);
        components.emplace_back(type, layout_rows(s, *t, value, e->id));
    }
    if (!type_name.empty() && components.empty()) return CommandResult::fail("entity " + id + " has no registered component " + type_name);
    o.emplace_back("id", Value(id));
    o.emplace_back("components", Value(std::move(components)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult inspector_tab_command(Session& s, const CommandArgs& a) {
    const std::string type = a.str("type"), strip = a.str("strip"), tab = a.str("tab");
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr) return CommandResult::fail("no registered type " + type);
    bool known = false;
    for (const auto layout_result = inspector_layout(*t); const InspectorEntry& e : layout_result.entries)
        for (const InspectorPlace& p : e.place) known = known || (p.kind == "tab" && p.name == strip && p.tab == tab);
    if (!known) return CommandResult::fail(type + " has no tab " + tab + " in the strip " + strip);
    s.inspector_tabs[type + "/" + strip] = tab;
    s.touch("inspector");
    Object o;
    o.emplace_back("type", Value(type));
    o.emplace_back("strip", Value(strip));
    o.emplace_back("tab", Value(tab));
    return CommandResult::success(Value(std::move(o)));
}

bool has_button(const schema::Type& t, std::string_view method) {
    const InspectorLayout l = inspector_layout(t);
    return std::any_of(l.entries.begin(), l.entries.end(), [&](const InspectorEntry& e) { return e.field == nullptr && e.method == method; });
}

CommandResult inspector_invoke_command(Session& s, const CommandArgs& a) {
    const std::string method = a.str("method"), window = a.str("window");
    std::string error;
    if (!window.empty()) {
        const schema::Type* t = window_type(window, error);
        if (t == nullptr) return CommandResult::fail(error);
        if (!has_button(*t, method)) return CommandResult::fail(window + " has no button " + method);
        Value out;
        if (!invoke_inspector_method(*t, method, inspector_window_value(s, *t), out, error)) return CommandResult::fail(error);
        s.inspector_window_values[window] = out;
        s.touch("inspector");
        Object o;
        o.emplace_back("window", Value(window));
        o.emplace_back("value", out);
        return CommandResult::success(Value(std::move(o)));
    }
    const std::string id = a.str("id"), type = a.str("type");
    const scene::Entity* e = entity_of(s, id, error);
    if (e == nullptr) return CommandResult::fail(error);
    const auto cit = e->components.find(type);
    const schema::Type* t = schema::find_type(type);
    if (cit == e->components.end() || t == nullptr) return CommandResult::fail("entity " + id + " has no registered component " + type);
    if (!has_button(*t, method)) return CommandResult::fail(type + " has no button " + method);
    Value before;
    {
        Instance read(*t);
        if (!read.read(cit->second, error)) return CommandResult::fail(error);
        before = read.json();  // the value as the method sees it, so a field the method left alone compares equal
    }
    Value out;
    if (!invoke_inspector_method(*t, method, cit->second, out, error)) return CommandResult::fail(error);
    // the fields the method changed, as one undo step
    std::vector<scene::Command> batch;
    Array changed;
    for (const schema::Field& f : t->fields) {
        const Value* now = out.find(std::string(f.name));
        const Value* was = before.find(std::string(f.name));
        if (now == nullptr || (was != nullptr && core::json::write_line(*was) == core::json::write_line(*now))) continue;
        batch.push_back(scene::cmd_set_property(scene::LocalId::parse(id), type, f.name, *now));
        changed.emplace_back(std::string(f.name));
    }
    if (!batch.empty()) {
        const scene::Result r = batch.size() == 1 ? s.apply(batch[0]) : s.apply(scene::cmd_batch(std::move(batch)));
        if (!r.ok) return CommandResult::fail(r.reason);
    }
    Object o;
    o.emplace_back("id", Value(id));
    o.emplace_back("type", Value(type));
    o.emplace_back("method", Value(method));
    o.emplace_back("changed", Value(std::move(changed)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult inspector_window_command(Session& s, const CommandArgs& a) {
    std::string error;
    const std::string type = a.str("type");
    const schema::Type* t = window_type(type, error);
    if (t == nullptr) return CommandResult::fail(error);
    Value value = inspector_window_value(s, *t);
    if (const Value* v = a.get("value")) {
        const std::string field = a.str("field");
        Value next = value;
        if (field.empty()) next = *v;
        else if (!set_path(next, field, *v)) return CommandResult::fail("no field " + field + " in " + type);
        Instance check(*t);
        if (!check.read(next, error)) return CommandResult::fail(error);
        value = check.json();
        s.inspector_window_values[type] = value;
        s.touch("inspector");
    }
    Object o;
    o.emplace_back("type", Value(type));
    o.emplace_back("title", Value(inspector_layout(*t).window));
    o.emplace_back("panel", Value("window:" + type));
    o.emplace_back("value", value);
    return CommandResult::success(Value(std::move(o)));
}

CommandResult inspector_windows_command(Session&, const CommandArgs&) {
    Array list;
    for (const auto& [panel, title] : inspector_windows()) {
        Object o;
        o.emplace_back("panel", Value(panel));
        o.emplace_back("title", Value(title));
        list.emplace_back(std::move(o));
    }
    Object o;
    o.emplace_back("windows", Value(std::move(list)));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kLayout[] = {{"id", "string", "entity id; its components' rows", false}, {"type", "string", "only this component", false},
                                    {"window", "string", "an attribute window's type instead of an entity", false}};
constexpr CommandParam kTab[] = {{"type", "string", "component or window type", true}, {"strip", "string", "the tab strip's name", true}, {"tab", "string", "the tab to show", true}};
constexpr CommandParam kInvoke[] = {{"method", "string", "the button's method", true}, {"id", "string", "entity id", false}, {"type", "string", "component type", false},
                                    {"window", "string", "an attribute window's type instead of an entity", false}};
constexpr CommandParam kNoParams[] = {{"", "", "", false}};
constexpr CommandParam kWindow[] = {{"type", "string", "the attribute window's type", true}, {"field", "string", "dotted field path; empty: the whole value", false},
                                    {"value", "any", "the new value of the field", false}};
}  // namespace

JAGE_EDITOR_COMMAND("inspector.layout", "Inspector Layout", "View", "", "the inspector's rows of an entity's components or an attribute window: place, visibility, state and buttons", kLayout, &inspector_layout_command, false, false, false, None);
JAGE_EDITOR_COMMAND("inspector.tab", "Inspector Tab", "View", "", "shows one tab of a tab strip of inspector attributes, kept per user", kTab, &inspector_tab_command, false, false, false, None);
JAGE_EDITOR_COMMAND("inspector.invoke", "Inspector Button", "Entity", "", "runs a button of inspector attributes: the method changes the component (one undo step) or the window's value", kInvoke, &inspector_invoke_command, false, false, true, Runs);
JAGE_EDITOR_COMMAND("inspector.window", "Attribute Window", "Window", "", "reads or sets the value of an attribute window, kept per user", kWindow, &inspector_window_command, false, false, false, None);
JAGE_EDITOR_COMMAND("inspector.windows", "Attribute Windows", "Window", "", "lists the attribute windows the game's types declare", kNoParams, &inspector_windows_command, false, false, false, None);

}  // namespace jage::editor
