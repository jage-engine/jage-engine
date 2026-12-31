#include "why_fields.hpp"

#include "jage/editor/game_view.hpp"
#include "jage/editor/ui_authoring.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/layout.hpp"

namespace jage::editor::why {
namespace {
void click(WhyQuery& q) {
    auto& s = q.session;
    const auto id = q.object.id;
    const auto fields = q.component("UiDocument");
    if (!present(fields)) {
        q.cause("click.document", "UI Document", q.name() + " has no UI Document. Select the object that holds the button.");
        return;
    }
    if (!flag(fields, "visible", true)) {
        q.change("click.off", "UiDocument", "visible", Value(true), q.name() + " takes no click because Visible is off.", "Turn On Visible");
        return;
    }
    const auto handle = ui_document_of(s, id);
    auto* document = handle ? scripting::bindings::ui_document(handle) : nullptr;
    if (!document) {
        q.pending("click.loading", "Markup", q.name() + " has no layout in Game View yet.");
        game_view(s).redraw();
        return;
    }
    ui::Element* target = nullptr;
    if (!q.element.empty()) target = document->find(q.element);
    else {
        const auto buttons = document->query("Button");
        if (buttons.size() == 1) target = buttons.front();
        if (buttons.empty()) target = &document->root();
    }
    const Value open(Object{{"entity", Value(id.str())}});
    if (!target) {
        q.cause("click.element", "Markup", q.element.empty() ? "Enter the name of the button to check in " + q.name() + "." :
                q.name() + " has no element called " + q.element + ".", "Open Markup", "ui.open", open);
        return;
    }
    const std::string label = target->name().empty() ? q.name() : target->name();
    for (auto* parent = target; parent; parent = parent->parent()) {
        if (parent->enabled()) continue;
        const auto off = parent->name().empty() ? std::string(parent->type()) : parent->name();
        q.cause("click.disabled", "Enabled", label + " takes no click because " + off + " is switched off. Check Enabled.", "Open Markup", "ui.open", open);
        break;
    }
    if (!target->picking()) {
        q.cause("click.pointer", "Picking", label + " ignores the pointer because Picking is off.", "Open Markup", "ui.open", open);
        return;
    }
    const auto box = target->box().world;
    if (box.width <= 0 || box.height <= 0) {
        q.cause("click.area", "Markup", label + " has no area to click in the last layout.", "Open Markup", "ui.open", open);
        return;
    }
    const float x = box.x + box.width * 0.5f, y = box.y + box.height * 0.5f;
    float scale = 1;
    for (const auto& d : scripting::bindings::ui_documents()) if (d.document == handle) scale = d.scale;
    auto* hit = ui::pick(document->root(), x, y);
    bool reaches = false;
    for (auto* parent = hit; parent; parent = parent->parent()) if (parent == target) reaches = true;
    scripting::bindings::UiPickInfo screen;
    const bool above = scripting::bindings::pick_screen_ui(x * scale, y * scale, screen) && screen.document_id != handle;
    q.proof = Value(Object{{"element", Value(label)}, {"x", Value(static_cast<double>(x * scale))}, {"y", Value(static_cast<double>(y * scale))}});
    if (above || (!reaches && hit)) {
        const auto cover = above ? (screen.element_name.empty() ? screen.element_type : screen.element_name) :
                                   (hit->name().empty() ? std::string(hit->type()) : hit->name());
        q.cause("click.covered", "Picking", label + " takes no click because " + cover + " is in front of it.", "Open Markup", "ui.open", open);
    } else if (reaches) q.observed = "The pointer reaches " + label + " at its centre in Game View.";
    else if (q.findings.empty()) q.cause("click.pointer", "Picking", "The pointer misses " + label + " at its centre.", "Open Markup", "ui.open", open);
}
JAGE_REGISTER(object_check_registry, ObjectCheck{"click", "10.pointer", &click});
}  // namespace
}  // namespace jage::editor::why
