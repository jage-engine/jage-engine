#include "world_audit.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/scene/project.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;

int cli_audit(std::span<const std::string_view> args) {
    if ((args.size() != 2 && args.size() != 3) || (args.size() == 3 && args[2] != "--json")) {
        core::emit(core::Severity::Error, "editor", "world audit <project> <scene-or-world> [--json]");
        return 2;
    }
    scene::Project project;
    WorldAudit report;
    std::string error;
    if (!project.open(args[0], error) || !audit_world(project, std::string(args[1]), report, error)) {
        core::emit(core::Severity::Error, "editor", "world audit: " + error);
        return 1;
    }
    if (args.size() == 3) std::printf("%s\n", core::json::write(report.json()).c_str());
    else {
        std::printf("%s: %zu findings, %zu walk lines, %zu water samples\n", report.name.c_str(), report.findings.size(), report.lines, report.samples);
        for (const AuditFinding& f : report.findings) std::printf("%s\n", f.text().c_str());
    }
    return 0;
}

struct InstallAudit {
    InstallAudit() noexcept { ecs::set_world_audit_command(&cli_audit); }
} install_audit;

struct AuditState final : CommandState {
    std::uint64_t project = 0;
    WorldAudit report;
    std::string error;
    std::size_t first = 0;
};

AuditState& audit_state(Session& s) {
    auto& slot = s.command_state("world.audit");
    if (!slot || static_cast<AuditState&>(*slot).project != s.project_revision()) {
        slot = std::make_unique<AuditState>();
        static_cast<AuditState&>(*slot).project = s.project_revision();
    }
    return static_cast<AuditState&>(*slot);
}

std::string target(Session& s) {
    if (s.active() == nullptr) return {};
    return s.world_editing() && s.in_edited_world(s.active()->name) ? s.world_editing()->world : s.active()->name;
}

// The saved world read and looked through, then `then` with what was found.
CommandResult audited(Session& s, const CommandArgs& args, const std::string& name, std::function<CommandResult(Session&)> then) {
    auto& st = audit_state(s);
    st.report = {};
    st.first = 0;
    st.error.clear();
    struct Found { WorldAudit report; std::string error; };
    const auto found = std::make_shared<Found>();
    return answer_beside(s, args, "Audit " + name, [found, name, root = s.resolved_root()] {
        scene::Project project;
        return project.open(root, found->error) && audit_world(project, name, found->report, found->error) ? CommandResult::success() : CommandResult::fail(found->error);
    }, [found, then = std::move(then)](Session& to, CommandResult r) {
        auto& now = audit_state(to);
        now.error = found->error;
        if (r.ok) now.report = std::move(found->report);
        to.touch("world.audit");
        return r.ok ? then(to) : r;
    });
}

CommandResult run_audit(Session& s, const CommandArgs& args) {
    return audited(s, args, args.str("world", target(s)), [](Session& to) { return CommandResult::success(audit_state(to).report.json()); });
}

CommandResult jump_to(Session& s, const CommandArgs& args) {
    auto& st = audit_state(s);
    if (target(s) != st.report.name) return CommandResult::fail("Open " + st.report.name + " before jumping to its findings");
    std::uint64_t index = 0;
    std::string error;
    if (st.report.findings.empty()) return CommandResult::fail("No findings in " + st.report.name);
    if (!args.whole("index", 0, 0, st.report.findings.size() - 1, index, error)) return CommandResult::fail(error);
    const auto& finding = st.report.findings[static_cast<std::size_t>(index)];
    const auto at = finding.position;
    auto& camera = s.camera;
    float right[3], up[3], forward[3];
    camera_axes(camera, right, up, forward);
    camera.focus = 6;
    camera.x = at.x - camera.focus * forward[0];
    camera.y = at.y - camera.focus * forward[1];
    camera.z = at.z - camera.focus * forward[2];
    s.camera_moved();
    return CommandResult::success(Value(Object{{"index", Value(index)}, {"position", finding.point()}}));
}

CommandResult jump(Session& s, const CommandArgs& args) {
    if (!audit_state(s).report.name.empty()) return jump_to(s, args);
    return audited(s, args, target(s), [args](Session& to) { return jump_to(to, args); });
}

class WorldAuditPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "world_audit"; }
    void build(Session& s, ui::Element& root) override {
        if (!s.has_project() || !s.active()) {
            add_child(root, "Label", "", "jage-hint", "Open a scene or world to inspect its saved content.");
            return;
        }
        auto& st = audit_state(s);
        auto& bar = add_child(root, "VisualElement", "world-audit-bar", "jage-panelbar");
        auto& run = add_child(bar, "Button", "world-audit-run", "", "Audit Saved World");
        run.on_click = [&s](ui::Element&) { (void)s.run("world.audit"); };
        if (!st.error.empty()) { add_child(root, "Label", "", "jage-hint", st.error); return; }
        if (st.report.name.empty()) return;
        if (st.report.name != target(s)) {
            add_child(root, "Label", "", "jage-hint", "Open " + st.report.name + " to see its findings.");
            return;
        }
        const auto count = st.report.findings.size();
        static constexpr std::size_t page = 50;
        const auto end = std::min(st.first + page, count);
        if (st.first != 0) add_child(bar, "Button", "world-audit-back", "", "Previous").on_click =
            [&s](ui::Element&) { auto& a = audit_state(s); a.first = a.first >= page ? a.first - page : 0; s.touch("world.audit"); };
        if (end < count) add_child(bar, "Button", "world-audit-next", "", "Next").on_click =
            [&s, end](ui::Element&) { audit_state(s).first = end; s.touch("world.audit"); };
        const std::string label = count == 0 ? "No findings" : std::to_string(st.first + 1) + " to " + std::to_string(end) + " of " + std::to_string(count);
        add_child(root, "Label", "", "jage-hint", st.report.name + "   " + label);
        auto& list = add_child(root, "ScrollView", "world-audit-list", "jage-grow");
        for (auto k = st.first; k < end; ++k) {
            const auto text = st.report.findings[k].text();
            auto& row = add_child(list, "Button", "world-audit-" + std::to_string(k), "jage-row", text);
            row.set_attribute("tooltip", text);
            row.on_click = [&s, k](ui::Element&) { (void)s.run("world.audit.jump", Value(Object{{"index", Value(static_cast<std::int64_t>(k))}})); };
        }
    }
};

constexpr CommandParam kTarget[] = {{"world", "string", "saved world or scene, by default the active one"}};
constexpr CommandParam kIndex[] = {{"index", "number", "zero-based finding in the report", true}};
JAGE_EDITOR_COMMAND("world.audit", "Audit Saved World", "Tools", "", "checks a saved world or scene and lists positioned findings in World Audit (manual 14)", kTarget, &run_audit, true, false, false, None);
JAGE_EDITOR_COMMAND("world.audit.jump", "Jump to World Finding", "Tools", "", "centres the Scene view on a finding of the saved world audit", kIndex, &jump, true, true, false, None);
}  // namespace

std::unique_ptr<Panel> make_world_audit_panel() { return std::make_unique<WorldAuditPanel>(); }
}  // namespace jage::editor
