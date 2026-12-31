#include "collider_check.hpp"

#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/editor/session.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/document.hpp"

namespace jage::editor {
namespace {
using core::json::Type;
using core::json::Value;

struct ColliderIssues final : CommandState {
    // one collider a document's list asked about, logged once its answer is known
    struct Asked { std::string document, name, key; std::uint64_t stable = 0; Value collider; };
    std::uint64_t project = 0, assets = 0;
    std::map<std::string, std::string, std::less<>> issues, before;  // by shape, mesh and size; `before`: of the assets as they were
    std::vector<Asked> asked;
};
constexpr std::string_view kJob = "collider-check";

std::string text_of(const Value& c, std::string_view field) {
    const Value* v = c.find(field);
    return v != nullptr && v->type() == Type::String ? v->as_string() : std::string();
}

std::string key_of(const Value& c) {
    const Value* size = c.find("size");
    return text_of(c, "shape") + " " + text_of(c, "mesh") + " " + (size != nullptr ? core::json::write(*size) : std::string());
}

// The issues of the project and assets as they are; what was asked for and not answered is carried over a change.
ColliderIssues& current(Session& s) {
    auto& slot = s.command_state(kJob);
    if (!slot) slot = std::make_unique<ColliderIssues>();
    auto& c = static_cast<ColliderIssues&>(*slot);
    if (c.project != s.project_revision()) c = ColliderIssues{};
    if (c.assets != s.assets_revision() && !c.issues.empty()) c.before = std::exchange(c.issues, {});
    c.project = s.project_revision();
    c.assets = s.assets_revision();
    return c;
}

// Reads and cooks one collider's mesh; false with the reason in `issue` when it did not read.
bool cook(assets::Database& db, const Value& collider, std::string& issue) {
    scene::Document one;
    one.create("collider", {}).components["Collider"] = collider;
    std::vector<physics::ColliderMesh> meshes = physics::collider_meshes_to_read(db, one, {});
    physics::read_collider_meshes(db, "", meshes);
    physics::Vec3 scale{1, 1, 1};
    if (const Value* size = collider.find("size"); size != nullptr && size->type() == Type::Array && size->as_array().size() == 3 && size->as_array()[0].is_number() && size->as_array()[1].is_number() && size->as_array()[2].is_number())
        scale = {static_cast<float>(size->as_array()[0].as_double()), static_cast<float>(size->as_array()[1].as_double()), static_cast<float>(size->as_array()[2].as_double())};
    for (const physics::ColliderMesh& m : meshes) {
        if (!m.read) { issue = m.error; return false; }
        if (physics::mesh_collider_builds(text_of(collider, "shape") == "Mesh" ? physics::ShapeKind::Mesh : physics::ShapeKind::Convex, scale, m.positions, m.indices, issue)) issue.clear();
    }
    return true;
}

bool needs_mesh(const Value& c) {
    const std::string shape = text_of(c, "shape");
    return shape == "Mesh" || shape == "Convex";
}

void settle(Session& s);

// The colliders cooked beside the frame, on a database of their own.
void check_beside(Session& s, std::vector<std::pair<std::string, Value>> wanted, bool diagnostic = false) {
    if (wanted.empty() || s.background_running(kJob)) return;
    struct Result { std::vector<std::pair<std::string, Value>> wanted; std::vector<std::string> issues; std::vector<std::uint8_t> read; };
    auto r = std::make_shared<Result>();
    r->wanted = std::move(wanted);
    r->issues.resize(r->wanted.size());
    r->read.resize(r->wanted.size());
    std::string error;
    const bool started = s.start_background(kJob, "Checking colliders", [r, root = s.project()->resolved_root()] {
        assets::Database db(root);
        if (!db.open()) return;
        for (std::size_t i = 0; i < r->wanted.size(); ++i) r->read[i] = cook(db, r->wanted[i].second, r->issues[i]) ? 1 : 0;
    }, [r, diagnostic, project = s.project_revision(), assets = s.assets_revision()](Session& done) {
        ColliderIssues& now = current(done);
        if (now.project == project && now.assets == assets)
            for (std::size_t i = 0; i < r->wanted.size(); ++i) {
                // one the job's database misses can be an import that is not saved yet
                if (r->read[i] != 0) now.issues.insert_or_assign(r->wanted[i].first, r->issues[i]);
                else if (!diagnostic) (void)collider_issue(done, r->wanted[i].second);
                else if (!r->issues[i].empty()) now.issues.insert_or_assign(r->wanted[i].first, r->issues[i]);
            }
        settle(done);
    }, error);
    if (!started && !diagnostic)
        for (const auto& [key, collider] : r->wanted) (void)collider_issue(s, collider);
}

// Logs what is answered and has the rest checked.
void settle(Session& s) {
    ColliderIssues& c = current(s);
    std::vector<std::pair<std::string, Value>> wanted;
    std::set<std::string, std::less<>> named;
    std::vector<ColliderIssues::Asked> open;
    std::map<std::pair<std::string, std::string>, std::vector<ColliderIssues::Asked>> answered;  // by document and reason
    for (ColliderIssues::Asked& a : c.asked) {
        const auto it = c.issues.find(a.key);
        if (it == c.issues.end()) {
            if (named.insert(a.key).second) wanted.emplace_back(a.key, a.collider);
            open.push_back(std::move(a));
        } else if (!it->second.empty()) {
            answered[{a.document, it->second}].push_back(std::move(a));
        }
    }
    c.asked = std::move(open);
    for (const auto& [group, objects] : answered) {
        const auto object = [](const ColliderIssues::Asked& a) { return "object \"" + a.name + "\" (" + scene::stable_ref_text(a.stable) + ")"; };
        std::string line = "scene " + group.first + ": " + object(objects.front()) + ": its Collider is left out, " + group.second;
        if (objects.size() > 1) line += "; " + std::to_string(objects.size()) + " objects in all, the next " + object(objects[1]);
        s.log(core::Severity::Error, "physics", line);
    }
    check_beside(s, std::move(wanted));
}
}  // namespace

std::string collider_issue(Session& s, const Value& collider) {
    if (!needs_mesh(collider) || s.project() == nullptr) return {};
    if (text_of(collider, "mesh").empty()) return "it names no mesh";
    const std::string key = key_of(collider);
    ColliderIssues& c = current(s);
    if (const auto it = c.issues.find(key); it != c.issues.end()) return it->second;
    const auto hold = s.asset_lock();
    if (s.assets() == nullptr) return c.issues[key];
    std::string issue;
    (void)cook(*s.assets(), collider, issue);
    c.issues.emplace(key, issue);
    return issue;
}

std::string shown_collider_issue(Session& s, const Value& collider, bool* pending) {
    if (pending) *pending = false;
    if ((!s.frame_loop && (!pending || !core::on_frame_thread())) || !needs_mesh(collider) || s.project() == nullptr || text_of(collider, "mesh").empty()) return collider_issue(s, collider);
    const std::string key = key_of(collider);
    const ColliderIssues& c = current(s);
    if (const auto it = c.issues.find(key); it != c.issues.end()) return it->second;
    if (pending) *pending = true;
    check_beside(s, {{key, collider}}, pending != nullptr);
    const auto old = c.before.find(key);
    return old != c.before.end() ? old->second : std::string();
}

void log_collider_issues(Session& s, const scene::Document& doc, std::string_view document) {
    if (s.project() == nullptr) return;
    ColliderIssues& c = current(s);
    std::erase_if(c.asked, [&](const ColliderIssues::Asked& a) { return a.document == document; });
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* e = doc.find(id);
        const auto it = e->components.find("Collider");
        // one without a mesh can get its shape from the game
        if (it == e->components.end() || !needs_mesh(it->second) || text_of(it->second, "mesh").empty()) continue;
        if (!s.frame_loop) (void)collider_issue(s, it->second);
        c.asked.push_back({std::string(document), e->name, key_of(it->second), e->stable, it->second});
    }
    settle(s);
}
}  // namespace jage::editor
