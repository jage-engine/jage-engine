#include "jage/framework/menu_stack.hpp"
#include "jage/framework/hints.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <utility>
#include "jage/core/saturate.hpp"
#include "jage/platform/adapter.hpp"
#include "screen_controls.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"

namespace jage::framework {

MenuStack::MenuStack(PauseRequests& pause, MenuHost host) : pause_(pause), host_(std::move(host)) {}
MenuStack::~MenuStack() { shutdown(); }

void MenuStack::shutdown() {
    cancel_text_input();
    feedback.stop();
    for (auto& command : queue_)
        if (command.opened.document && host_.close) host_.close(command.opened);
    queue_.clear();
    completions_.clear();
    settings_ = nullptr;
    blocked_ = false;
    while (!entries_.empty()) {
        auto& e = entries_.back();
        pause_.release(e.request);
        if (host_.close) host_.close(e.view);
        entries_.pop_back();
    }
}

bool MenuStack::register_screen(ScreenDesc desc) {
    if (desc.id.empty() || desc.markup.empty()) return false;
    return registry_.try_emplace(desc.id, std::move(desc)).second;
}

const ScreenDesc* MenuStack::find(std::string_view id) const {
    const auto it = registry_.find(id);
    return it == registry_.end() ? nullptr : &it->second;
}

bool MenuStack::install(const MenuManifest& manifest) {
    if (!entries_.empty() || busy_) return false;
    auto merged = registry_;
    for (const auto& screen : manifest.screens)
        if (screen.id.empty() || screen.markup.empty() || !merged.emplace(screen.id, screen).second) return false;
    if ((!manifest.start.empty() && !merged.contains(manifest.start)) ||
        (!manifest.pause.empty() && !merged.contains(manifest.pause))) return false;
    registry_.swap(merged);
    start_screen = manifest.start;
    pause_screen = manifest.pause;
    return true;
}

std::string_view MenuStack::top() const { return entries_.empty() ? std::string_view{} : entries_.back().screen->id; }
ScreenView MenuStack::view() const { return entries_.empty() ? ScreenView{} : entries_.back().view; }
bool MenuStack::pause_honoured() const {
    for (const auto& entry : entries_) if (pause_.honoured(entry.request)) return true;
    return false;
}

bool MenuStack::push(std::string_view id, std::uint64_t args) { return enqueue(Op::Push, id, args); }
bool MenuStack::replace(std::string_view id, std::uint64_t args) { return enqueue(Op::Replace, id, args); }
bool MenuStack::pop() { return enqueue(Op::Pop); }
bool MenuStack::pop_to(std::string_view id) { return enqueue(Op::PopTo, id); }
void MenuStack::clear() { (void)enqueue(Op::Clear); }
bool MenuStack::back() { return enqueue(Op::Back); }
bool MenuStack::open_pause() { return entries_.empty() && !pause_screen.empty() && push(pause_screen); }

bool MenuStack::present(ScreenDesc screen) {
    auto instance = std::make_shared<ScreenDesc>(std::move(screen));
    return enqueue(Op::Push, instance->id, 0, instance);
}

bool MenuStack::enqueue(Op op, std::string_view id, std::uint64_t args, std::shared_ptr<ScreenDesc> instance) {
    if (!instance && (op == Op::Push || op == Op::Replace || op == Op::PopTo) && !find(id)) {
        feedback.request(Cue::Error, {});
        return false;
    }
    if (blocked_ && op == Op::Back) return true;
    queue_.push_back({op, std::string(id), args, std::move(instance), {}});
    return busy_ || blocked_ || drain();
}

bool MenuStack::drain() {
    JAGE_PROFILE_ZONE("framework.menu", "framework");
    busy_ = true;
    bool ok = true;
    for (unsigned count = 0; !queue_.empty(); ++count) {
        if (count == 2048) { ok = false; queue_.clear(); break; }
        auto next = std::move(queue_.front());
        queue_.pop_front();
        blocked_ = false;
        if (!execute(next)) {
            if (count == 0) ok = false;
            feedback.request(Cue::Error, {});
            if (host_.notify && (next.op == Op::Push || next.op == Op::Replace))
                host_.notify(ScreenEvent::OpenFailed, next.id, {}, next.args);
            if (next.instance && next.instance->completed) next.instance->completed();
        }
        if (blocked_) {
            queue_.push_front(std::move(next));
            break;
        }
        for (auto& finish : completions_) finish();
        completions_.clear();
    }
    busy_ = false;
    jage::core::counter("menu.depth", "framework", static_cast<std::int64_t>(depth()));
    return ok;
}

BackAnswer MenuStack::send(ScreenEvent event) {
    auto& e = entries_.back();
    const auto answer = e.screen->handler ? e.screen->handler(event, e.screen->id, e.view, e.args) : BackAnswer::Default;
    if (!host_.notify) return answer;
    const auto other = host_.notify(event, e.screen->id, e.view, e.args);
    return other == BackAnswer::Default ? answer : other;
}

void MenuStack::cover() {
    cancel_text_input();
    auto& e = entries_.back();
    if (auto* doc = e.view.document) {
        e.focus = doc->focused() ? doc->focused()->name() : "";
        doc->pointer_cancel();
        doc->focus(nullptr);
        doc->root().set_enabled(false);
        doc->root().remove_class("jage-screen--entering");
        doc->root().remove_class("jage-screen--revealing");
        doc->root().add_class("jage-screen--covered");
        (void)doc->update(0);
    }
    send(ScreenEvent::Covered);
}

namespace {
bool enabled(const Settings* registry, std::string_view key, bool fallback) {
    if (registry && registry->visible(key)) {
        if (const auto* value = std::get_if<bool>(registry->get(key))) return *value;
    }
    return fallback;
}
}  // namespace

bool MenuStack::reduced() const { return enabled(settings_, "accessibility.reduced_motion", false); }

void MenuStack::begin(bool entering) {
    auto& e = entries_.back();
    e.entering = entering;
    e.waiting = false;
    if (auto* doc = e.view.document) {
        auto& root = doc->root();
        root.toggle_class("jage-screen--entering", entering);
        root.toggle_class("jage-screen--exiting", !entering);
        root.toggle_class("jage-reduced-motion", reduced());
        if (!entering) {
            root.remove_class("jage-screen--revealing");
            doc->pointer_cancel();
            root.set_enabled(false);
        }
        (void)doc->update(0);
    }
    if (!reduced() && host_.notify)
        e.waiting = host_.notify(entering ? ScreenEvent::EnterTransition : ScreenEvent::ExitTransition,
                                 e.screen->id, e.view, e.args) == BackAnswer::Handled;
}

bool MenuStack::pending(Entry& e) {
    if (reduced()) return false;
    if (e.waiting)
        e.waiting = host_.notify(ScreenEvent::TransitionPending, e.screen->id, e.view, e.args) == BackAnswer::Handled;
    return e.waiting || (e.screen->transition_pending && e.screen->transition_pending(e.view, e.entering)) ||
           (e.view.document && !e.view.document->root().transitions.empty());
}

bool MenuStack::leave() {
    cancel_text_input();
    auto& e = entries_.back();
    if (!e.exiting) {
        e.exiting = true;
        begin(false);
    }
    if (pending(e)) { blocked_ = true; return false; }
    send(ScreenEvent::Exit);
    if (e.bound && settings_ && !settings_->save()) {
        feedback.request(Cue::Error, e.screen->sounds);
        jage::core::emit(jage::core::Severity::Error, "framework", "cannot save settings on menu close");
    }
    if (e.screen->completed) completions_.push_back(e.screen->completed);
    pause_.release(e.request);
    if (host_.close) host_.close(e.view);
    entries_.pop_back();
    return true;
}

namespace {
jage::ui::Element* find_active_field(jage::ui::Document& doc, std::uint64_t id) {
    if (id == 0) return nullptr;
    jage::ui::Element* found = nullptr;
    doc.root().visit([&](jage::ui::Element& el) {
        if (!found && el.id() == id && el.text_field()) found = &el;
    });
    if (!found) return nullptr;
    for (const jage::ui::Element* p = found; p != nullptr; p = p->parent()) {
        if (!p->enabled() || p->style().display == jage::ui::Display::None ||
            p->style().visibility == jage::ui::Visibility::Hidden)
            return nullptr;
    }
    return found;
}

// A hidden control is passed over: the caller takes another one.
void offer_focus(jage::ui::Document& doc, const std::string& name) {
    if (name.empty()) return;
    jage::ui::Element* e = doc.find(name);
    if (e == nullptr || doc.can_focus(*e)) doc.focus(e);
}
}  // namespace

void MenuStack::observe(jage::ui::Document& doc) {
    doc.set_sounds_enabled(false);
    doc.on_text_input_request = [this, previous = std::move(doc.on_text_input_request)](jage::ui::Element& element) {
        if (previous && previous(element)) return true;
        if (entries_.empty() || entries_.back().exiting || element.document() != view().document) return false;
        if (text_input_open_) return text_input_doc_ == element.document() && text_input_field_id_ == element.id();
        if (!element.text_field() || !element.enabled() || !is_handheld_session()) return false;
        return request_text_input_for(*element.document(), element) == PlatformResult::Ok;
    };
    doc.root().on_navigation = [this, previous = std::move(doc.root().on_navigation)](jage::ui::Element& root, jage::ui::NavigationEvent& e) {
        if (previous) previous(root, e);
        if (e.kind == jage::ui::NavigationEvent::Kind::Cancel && !e.prevented && !e.stopped && root.document() == view().document) {
            entries_.back().cancel = true;
            e.prevented = e.stopped = true;
        }
    };
    doc.on_event = [this, previous = std::move(doc.on_event)](jage::ui::Element& element, std::string_view event) {
        if (element.document() == view().document && !entries_.empty() && !entries_.back().exiting) {
            const bool outer = std::exchange(busy_, true);
            const auto& sounds = entries_.back().screen->sounds;
            if (event == "focus" && !outer && element.document()->focus_visible()) feedback.request(Cue::Move, sounds, &element);
            if (event == "click" && element.type() == "Button")
                feedback.request(element.attribute("data-cancel") == "true" ? Cue::Back : Cue::Confirm, sounds, &element);
            if (event == "change" && edit_control(*this, element)) feedback.request(Cue::Tick, sounds, &element);
            if (event == "focus") {
                if (text_input_open_ && (element.document() != text_input_doc_ || element.id() != text_input_field_id_))
                    cancel_text_input();
                if (element.id() != suppressed_field_id_) suppressed_field_id_ = 0;
                if (!suppress_text_input_focus_ && element.text_field() && element.enabled() && element.id() != suppressed_field_id_ && is_handheld_session())
                    (void)request_text_input_for(*element.document(), element);
            } else if (event == "blur" && element.id() == suppressed_field_id_ && !suppress_text_input_focus_) {
                suppressed_field_id_ = 0;
            }
            busy_ = outer;
        }
        if (previous) previous(element, event);
    };
}

void MenuStack::refresh() {
    bool visible = true;
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
        auto* doc = it->view.document;
        if (doc && visible != it->shown) {
            if (visible) doc->root().remove_inline_property("display");
            else doc->root().set_inline_property("display", "none");
            it->shown = visible;
        }
        visible = visible && (it->screen->overlay || it->screen->modal);
    }
    if (auto* doc = view().document) {
        auto& root = doc->root();
        root.set_enabled(true);
        apply_readability(*doc, settings_);
        if (root.has_class("jage-screen--covered")) {
            root.remove_class("jage-screen--covered");
            root.add_class("jage-screen--revealing");
        }
        (void)doc->update(0);
        const auto& e = entries_.back();
        offer_focus(*doc, e.focus);
        if (!doc->focused()) offer_focus(*doc, e.screen->default_focus);
        if (!doc->focused()) doc->focus_next();
    }
}

bool MenuStack::execute(Command& command) {
    const auto op = command.op;
    if (op == Op::Push || op == Op::Replace) {
        const bool replacing = op == Op::Replace && !entries_.empty();
        const auto index = depth() - (replacing ? 1u : 0u);
        if (index >= 1000) return false;
        const auto* screen = command.instance ? command.instance.get() : find(command.id);
        const int order = 1000 + static_cast<int>(index);
        auto& opened = command.opened;
        if (!opened.document) {
            if (host_.open) opened = host_.open(*screen, order);
            if ((host_.open || screen->prepare) && !opened.document) return false;
            if (screen->prepare && !screen->prepare(*opened.document)) {
                if (host_.close) host_.close(opened);
                return false;
            }
        }
        if (replacing) {
            if (!leave()) {
                if (opened.document) {
                    opened.document->root().set_inline_property("display", "none");
                    opened.document->set_sorting_order(order - 1);
                }
                return true;
            }
        } else if (!entries_.empty()) cover();
        if (opened.document) {
            if (replacing) opened.document->root().remove_inline_property("display");
            opened.document->set_sorting_order(order);
            opened.document->set_modal(true);
            install_hint_bar(*opened.document);
        }
        const auto token = screen->pauses ? pause_.acquire(screen->id, screen->allow_remote_pause) : 0;
        entries_.push_back({screen, opened, command.args, token, {}, command.instance});
        if (opened.document) {
            entries_.back().bound = bind_controls(*this, *opened.document);
            observe(*opened.document);
        }
        send(ScreenEvent::Created);
        refresh();
        send(ScreenEvent::Enter);
        begin(true);
        feedback.request(Cue::Open, screen->sounds, opened.document ? &opened.document->root() : nullptr);
    } else {
        if (op == Op::Back) {
            if (entries_.empty()) return open_pause();
            const auto response = send(ScreenEvent::Back);
            if (response == BackAnswer::Default && entries_.back().screen->back == BackBehaviour::Ignore) return false;
            const jage::ui::Element* target = view().document ? (view().document->focused() ? view().document->focused() : &view().document->root()) : nullptr;
            feedback.request(Cue::Back, entries_.back().screen->sounds, target);
            if (response == BackAnswer::Handled) return true;
            command.op = Op::Pop;
        }
        if (entries_.empty()) return op == Op::Clear;
        if (op == Op::PopTo) {
            if (top() == command.id) return true;
            if (std::none_of(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.screen->id == command.id; })) return false;
            while (top() != command.id) if (!leave()) return true;
        } else if (op == Op::Clear) {
            while (!entries_.empty()) if (!leave()) return true;
        } else if (!leave()) return true;
        if (!entries_.empty()) { refresh(); send(ScreenEvent::Revealed); }
    }
    if (auto* doc = view().document) reader_events.update(*doc, settings_, top(), true);
    if (host_.notify) host_.notify(ScreenEvent::Changed, top(), view(), 0);
    return true;
}

void MenuStack::update(float dt) {
    if (busy_) return;
    if (const std::uint64_t wanted = std::exchange(text_input_wanted_, 0); wanted != 0 && view().document && !entries_.back().exiting) {
        auto* doc = view().document;
        busy_ = true;
        (void)doc->update(0);
        busy_ = false;
        auto* field = doc->focused();
        if (queue_.empty() && field && field->id() == wanted) (void)request_text_input_for(*doc, *field, true);
    }
    if (text_input_open_) {
        const bool alive = !entries_.empty() && !entries_.back().exiting &&
                           view().document == text_input_doc_ && text_input_doc_ != nullptr &&
                           find_active_field(*text_input_doc_, text_input_field_id_) != nullptr;
        if (!alive) cancel_text_input();
    }
    if (platform_ && text_input_open_) (void)platform_->poll_text_input();
    if (!queue_.empty()) drain();
    if (!entries_.empty() && std::exchange(entries_.back().cancel, false)) back();
    if (auto* doc = view().document; doc && !blocked_) {
        busy_ = true;
        auto& e = entries_.back();
        auto& root = doc->root();
        root.toggle_class("jage-reduced-motion", reduced());
        if ((e.entering || root.has_class("jage-screen--revealing")) && !pending(e)) {
            root.remove_class("jage-screen--entering");
            root.remove_class("jage-screen--revealing");
            e.entering = false;
        }
        if (e.screen->frame) e.screen->frame(*doc, dt);
        if (e.bound) refresh_controls(*this, *doc);
        apply_readability(*doc, settings_);
        if (!doc->focused() && !text_input_open_) {
            offer_focus(*doc, e.screen->default_focus);
            if (!doc->focused()) doc->focus_next();
        }
        if (queue_.empty()) reader_events.update(*doc, settings_, top(), false);
        busy_ = false;
        if (!queue_.empty()) drain();
    }
    feedback.update(dt, enabled(settings_, "controls.vibration", true), enabled(settings_, "controls.reduce_vibration", false));
}

std::vector<std::string> MenuStack::registered() const {
    std::vector<std::string> ids;
    for (const auto& e : entries_) if (!e.instance && !e.exiting) ids.push_back(e.screen->id);
    return ids;
}

std::string MenuStack::dump() const {
    jage::core::json::Array result;
    for (const auto& e : entries_) {
        auto* doc = e.view.document;
        const auto& focus = doc && doc->focused() ? doc->focused()->name() : e.focus;
        result.emplace_back(jage::core::json::Object{{"id", e.screen->id}, {"focus", focus}, {"visible", e.shown},
                                              {"paused", pause_.honoured(e.request)}});
    }
    return jage::core::json::write(jage::core::json::Value(std::move(result)));
}


namespace {
std::uint32_t parse_max_chars(const jage::ui::Element& el, bool multiline) noexcept {
    const std::string attr = el.attribute("max-length");
    if (!attr.empty()) {
        std::uint32_t parsed = 0;
        const auto res = std::from_chars(attr.data(), attr.data() + attr.size(), parsed);
        if (res.ec == std::errc{} && res.ptr == attr.data() + attr.size() && parsed > 0)
            return std::min<std::uint32_t>(parsed, 4096u);
    }
    return multiline ? 1024u : 256u;
}
}  // namespace

bool MenuStack::is_handheld_session() const {
    return (platform_ && platform_->handheld_session()) || jage::platform::adapter().handheld_mode;
}

PlatformResult MenuStack::request_text_input() {
    auto* doc = view().document;
    if (!doc || entries_.empty() || entries_.back().exiting) return PlatformResult::NotFound;
    auto* focused = doc->focused();
    if (!focused || !focused->text_field()) return PlatformResult::NotFound;
    return request_text_input_for(*doc, *focused);
}

PlatformResult MenuStack::request_text_input_for(jage::ui::Document& doc, jage::ui::Element& element, bool laid_out) {
    if (!doc.can_focus(element)) return PlatformResult::InvalidArgument;
    if (text_input_open_ && (text_input_doc_ != &doc || text_input_field_id_ != element.id() ||
                             !text_input_doc_ || !find_active_field(*text_input_doc_, text_input_field_id_))) {
        cancel_text_input();
    }
    const bool available = platform_ && platform_->text_input_available();
    // shown or added since the last pass: the request carries the field's box, which the pass in update() makes
    if (!laid_out && (!find_active_field(doc, element.id()) || element.box().world.width <= 0)) {
        text_input_wanted_ = element.id();
        return available ? PlatformResult::Ok : PlatformResult::NotSupported;
    }
    if (!available) {
        if (on_text_input_fallback) on_text_input_fallback(doc, element);
        return PlatformResult::NotSupported;
    }
    if (text_input_open_) return PlatformResult::Busy;
    TextInputRequest req;
    const bool protect = element.password_protected();
    req.mode = protect ? TextInputMode::Password : element.multiline() ? TextInputMode::MultiLine : TextInputMode::SingleLine;
    req.description = element.attribute("placeholder");
    if (req.description.empty()) req.description = element.attribute("label");
    if (req.description.empty()) req.description = std::string(element.name());
    if (!protect) {
        req.initial = element.type() == "NumberField" && element.text().empty() ? element.display_text() : element.text();
    }
    req.max_chars = parse_max_chars(element, req.mode == TextInputMode::MultiLine);
    const float scale = doc.pixel_grid() > 0 ? doc.pixel_grid() : 1.0f;
    const jage::ui::Rect box = element.box().world;
    req.x = jage::core::saturate_cast<int>(std::round(box.x * scale));
    req.y = jage::core::saturate_cast<int>(std::round(box.y * scale));
    req.width = jage::core::saturate_cast<int>(std::round(box.width * scale));
    req.height = jage::core::saturate_cast<int>(std::round(box.height * scale));

    text_input_doc_ = &doc;
    text_input_field_id_ = element.id();
    text_input_open_ = true;
    const PlatformResult status = platform_->request_text_input(req, [this](const TextInputReply& reply) {
        apply_text_input(reply);
    });
    if (status != PlatformResult::Ok) {
        text_input_open_ = false;
        text_input_doc_ = nullptr;
        text_input_field_id_ = 0;
        if (status == PlatformResult::NotSupported && on_text_input_fallback) on_text_input_fallback(doc, element);
    } else if (text_input_open_ && element.type() == "NumberField") {
        doc.cancel_text_entry(element);
    }
    return status;
}

void MenuStack::apply_text_input(const TextInputReply& reply) {
    jage::ui::Document* target_doc = text_input_doc_;
    const std::uint64_t field_id = text_input_field_id_;
    text_input_open_ = false;
    text_input_doc_ = nullptr;
    text_input_field_id_ = 0;
    if (!target_doc || entries_.empty() || view().document != target_doc || entries_.back().exiting) return;
    jage::ui::Element* field = find_active_field(*target_doc, field_id);
    if (!field) return;
    const auto sounds = entries_.back().screen->sounds;
    const bool outer = std::exchange(busy_, true);
    bool accepted = true;
    if (reply.submitted) {
        accepted = target_doc->submit_text_entry(*field, reply.text);
    } else {
        target_doc->cancel_text_entry(*field);
    }
    const bool same_screen = !entries_.empty() && view().document == target_doc && !entries_.back().exiting;
    jage::ui::Element* live = same_screen ? find_active_field(*target_doc, field_id) : nullptr;
    feedback.request(reply.submitted ? (accepted ? Cue::Confirm : Cue::Error) : Cue::Back, sounds, live);
    // Return focus to the field if still alive without re-triggering the handheld keyboard in a loop.
    if (live && queue_.empty()) {
        const bool prev_suppress = suppress_text_input_focus_;
        suppress_text_input_focus_ = true;
        suppressed_field_id_ = live->id();
        target_doc->set_focus_visible(true);
        if (target_doc->can_focus(*live)) target_doc->focus(live);
        if (live->type() == "NumberField") target_doc->cancel_text_entry(*live);
        suppress_text_input_focus_ = prev_suppress;
    }
    busy_ = outer;
    if (!outer && !queue_.empty()) drain();
}

void MenuStack::cancel_text_input() {
    const bool was_open = text_input_open_;
    text_input_open_ = false;
    text_input_doc_ = nullptr;
    text_input_field_id_ = 0;
    if (was_open && platform_) platform_->cancel_text_input();
}

}  // namespace jage::framework
