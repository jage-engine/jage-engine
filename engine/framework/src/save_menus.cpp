#include "jage/framework/save_menus.hpp"
#include "jage/framework/dialogs.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

#include <algorithm>
#include <utility>

namespace jage::framework {
namespace {
using namespace jage;
using namespace jage::persist;
using ui::Document;
using ui::Element;
using Access = std::function<bool(const std::function<void(SaveSystem&)>&)>;

double now() { return static_cast<double>(platform::monotonic_ns()) / 1e9; }

std::string name(SlotId id) {
    return std::string(id.kind == SlotKind::Manual ? "manual-" : id.kind == SlotKind::Autosave ? "auto-" : "quick-") + std::to_string(id.index);
}

std::string details(const SlotInfo& info) {
    char date[20]{};
    platform::format_local(std::clamp<std::int64_t>(info.saved_utc, 0, INT64_MAX / 1000000000) * 1000000000, date);
    const auto seconds = core::saturate_cast<std::uint32_t>(info.playtime);
    const auto two = [](std::uint32_t n) { return (n < 10 ? "0" : "") + std::to_string(n); };
    return std::string(date) + "   " + std::to_string(seconds / 3600) + ":" + two(seconds / 60 % 60) + ":" + two(seconds % 60);
}

struct Page : std::enable_shared_from_this<Page> {
    MenuStack& stack;
    Access access;
    SaveMenuGame game;
    bool saving;
    std::uint64_t revision = UINT64_MAX, language = 0;
    float indicator = 0;
    std::function<void()> action;
    bool open = true, showing = false;

    Page(MenuStack& menus, Access store, SaveMenuGame callbacks, SavePage mode)
        : stack(menus), access(std::move(store)), game(std::move(callbacks)), saving(mode == SavePage::Save) {}

    void notice(std::string title, std::string body = {}) {
        Dialog dialog;
        dialog.title = std::move(title);
        dialog.body = std::move(body);
        message(stack, std::move(dialog));
    }

    void ask(std::string title, const SlotInfo& info, std::function<void()> accept) {
        Dialog dialog;
        dialog.title = std::move(title);
        dialog.body = info.title;
        dialog.destructive = true;
        confirm(stack, std::move(dialog), [self = shared_from_this(), accept = std::move(accept)](bool yes) {
            if (self->open && yes) accept();
        });
    }

    void conflict(const SlotInfo& info, SavePayload mine) {
        Dialog dialog;
        dialog.title = "jage.save.conflict";
        dialog.body = mine.title + "\n" + info.title + "  " + details(info);
        dialog.destructive = true;
        dialog.answers = {"jage.cancel", "jage.save.mine", "jage.save.stored"};
        if (game.merge && info.compatible && !info.empty) dialog.answers.emplace_back("jage.save.merge");
        dialog.cancel = 0;
        choose(stack, std::move(dialog), [self = shared_from_this(), info, mine = std::move(mine)](int answer) {
            if (self->open && answer > 0) self->resolve(info, mine, answer);
        });
    }

    void resolve(const SlotInfo& info, const SavePayload& mine, int answer) {
        std::optional<SavePayload> merged;
        std::string error;
        if (answer == 3) {
            SavePayload stored;
            SlotInfo current;
            MigrationReport report;
            bool ok = false;
            access([&](SaveSystem& saves) {
                if (!saves.guard().blocked()) ok = saves.preview(info.slot, stored, current, report, error);
                else error = saves.guard().reason();
            });
            if (!ok || current.generation != info.generation || !(merged = game.merge(mine, stored))) {
                notice("jage.save.failed", error);
                return;
            }
        }
        bool ok = false;
        access([&](SaveSystem& saves) {
            if (saves.info(info.slot).generation != info.generation) error = "jage.save.changed";
            else ok = saves.resolve_conflict(info.slot, answer != 2, merged ? &*merged : &mine, now(), error);
        });
        if (!ok) notice("jage.save.failed", error);
        else if (answer != 2) indicator = 2;
        revision = UINT64_MAX;
    }

    void write(const SlotInfo& expected) {
        std::string reason;
        if (!access([&](SaveSystem& saves) { if (saves.guard().blocked()) reason = saves.guard().reason(); })) {
            notice("jage.save.failed");
            return;
        }
        if (!reason.empty()) { notice("jage.save.refused", reason); return; }
        auto data = game.capture();
        if (!data) { notice("jage.save.failed"); return; }
        SlotInfo current;
        SaveResult result = SaveResult::Failed;
        access([&](SaveSystem& saves) {
            const auto slot = expected.slot;
            current = saves.info(slot);
            data->playtime = saves.playtime();
            if (current.generation != expected.generation || current.empty != expected.empty) result = SaveResult::Conflict;
            else if (slot.kind == SlotKind::Quicksave) result = saves.quicksave(*data, now(), reason);
            else result = saves.save(slot, *data, now(), reason);
        });
        switch (result) {
        case SaveResult::Saved: indicator = 2; break;
        case SaveResult::Conflict: conflict(current, std::move(*data)); break;
        case SaveResult::Refused: notice("jage.save.refused", reason); break;
        case SaveResult::Delayed: notice("jage.save.budget"); break;
        default: notice("jage.save.failed"); break;
        }
    }

    void load(const SlotInfo& expected) {
        SavePayload payload;
        SlotInfo info;
        MigrationReport report;
        std::string error;
        std::uint32_t guard = 0;
        bool ok = false;
        access([&](SaveSystem& saves) {
            if (saves.info(expected.slot).generation != expected.generation) { error = "jage.save.changed"; return; }
            guard = saves.guard().begin("jage.save.loading");
            ok = saves.load(expected.slot, payload, info, report, error);
        });
        if (ok) ok = game.apply(payload);
        if (guard) access([&](SaveSystem& saves) { saves.guard().end(guard); });
        if (!ok) { notice("jage.save.load_failed", error == "jage.save.changed" ? error : ""); return; }
        if (open) stack.pop();
        if (info.backup) notice("jage.save.recovered");
    }

    void erase(const SlotInfo& expected) {
        bool ok = false;
        std::string error;
        access([&](SaveSystem& saves) {
            if (saves.info(expected.slot).generation != expected.generation) error = "jage.save.changed";
            else ok = saves.remove(expected.slot, error);
        });
        if (!ok) notice("jage.save.delete_failed", error == "jage.save.changed" ? error : "");
    }

    void select(const SlotInfo& info, bool remove, bool conflicted) {
        if (remove) ask("jage.save.delete_ask", info, [this, info] { erase(info); });
        else if (conflicted || saving) {
            if (info.empty || conflicted) write(info);
            else ask("jage.save.overwrite", info, [this, info] { write(info); });
        } else if (!info.compatible && info.generation) notice("jage.save.incompatible");
        else if (game.dirty && game.dirty()) ask("jage.save.discard", info, [this, info] { load(info); });
        else load(info);
    }

    void row(Document& doc, Element& rows, const SlotInfo& info, bool conflicted) {
        const auto slot = info.slot;
        auto text = [&](std::string_view key) { return doc.localization()->localize(key); };
        const auto kind = slot.kind == SlotKind::Manual ? text("jage.save.slot") + " " + std::to_string(slot.index + 1) :
                          text(slot.kind == SlotKind::Autosave ? "jage.save.auto" : "jage.save.quick");
        std::string label = kind + "   " + (info.empty ? text("jage.save.empty") : info.title);
        if (conflicted) label += "   " + text("jage.save.conflict");
        if (!info.compatible) label += "   " + text("jage.save.incompatible");
        if (!info.empty) label += "\n" + info.detail + "   " + details(info);
        auto line = ui::make_element("VisualElement");
        line->add_class("jage-save__row");
        auto add = [&](bool remove) {
            auto button = ui::make_element("Button");
            button->set_name((remove ? "delete-" : "") + name(slot));
            button->add_class("jage-menu__button");
            if (!remove) button->add_class("jage-save__slot");
            button->set_text(remove ? text("jage.save.delete") : label);
            button->on_click = [this, info, remove, conflicted](Element&) {
                action = [this, info, remove, conflicted] { select(info, remove, conflicted); };
            };
            button->on_focus = [&rows](Element& target) {
                const auto& box = target.box().world;
                const auto& view = rows.box().world;
                const auto y = box.y - view.y;
                if (y < 0 || y + box.height > view.height) rows.document()->scroll_by(rows, y < 0 ? y : y + box.height - view.height);
            };
            line->add(std::move(button));
        };
        add(false);
        if (!info.empty) add(true);
        rows.add(std::move(line));
    }

    bool refresh(Document& doc) {
        const auto locale = doc.localization()->version();
        std::vector<SlotInfo> list;
        std::vector<SlotId> conflicts;
        bool rebuild = false;
        if (!access([&](SaveSystem& saves) {
            const auto generation = saves.revision();
            if (revision == generation && language == locale) return;
            revision = generation;
            language = locale;
            rebuild = true;
            list = saves.list();
            for (const auto& info : list) {
                const auto known = saves.known_generation(info.slot);
                if (known && known != info.generation && info.compatible) conflicts.push_back(info.slot);
            }
        })) return false;
        if (!rebuild) return true;
        JAGE_PROFILE_ZONE("framework.save_rows", "framework");
        const auto focus = doc.focused() ? doc.focused()->name() : std::string();
        auto& rows = *doc.find("rows");
        rows.clear_children();
        if (!saving) std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.saved_utc > b.saved_utc; });
        bool any = false;
        for (const auto& info : list) {
            const bool conflicted = std::ranges::find(conflicts, info.slot) != conflicts.end();
            if (saving ? info.slot.kind == SlotKind::Autosave : info.empty && !conflicted) continue;
            row(doc, rows, info, conflicted);
            any = true;
        }
        if (!any) {
            auto empty = ui::make_element("Label");
            empty->set_name("empty");
            empty->set_attribute("loc", "jage.save.none");
            rows.add(std::move(empty));
        }
        doc.pull_localization();
        if (!focus.empty()) doc.focus(doc.find(focus));
        return true;
    }
};

bool present(MenuStack& stack, Access access, SaveMenuGame game, SavePage mode) {
    if (!game.capture || (mode == SavePage::Load && !game.apply)) return false;
    auto page = std::make_shared<Page>(stack, std::move(access), std::move(game), mode);
    ScreenDesc screen;
    screen.id = page->saving ? "jage.save" : "jage.load";
    screen.markup = "ui/menus/saves.xml";
    screen.modal = screen.pauses = true;
    screen.prepare = [page](Document& doc) {
        if (!doc.localization() || !doc.find("title") || !doc.find("rows") || !doc.find("back") ||
            !doc.find("status") || !doc.find("icon")) return false;
        doc.find("title")->set_attribute("loc", page->saving ? "jage.save.title" : "jage.save.load");
        doc.find("icon")->set_inline_property("display", "none");
        doc.find("back")->on_click = [p = page.get()](Element&) { p->action = [p] { p->stack.back(); }; };
        return page->refresh(doc);
    };
    screen.frame = [page](Document& doc, float dt) {
        page->indicator = std::max(page->indicator - dt, 0.0f);
        if (!page->action && doc.focused()) {
            bool remove = platform::key_pressed(platform::Key::R);
            for (std::uint32_t i = 0; i < platform::kMaxGamepads; ++i)
                remove |= platform::gamepad_pressed(i, platform::GamepadButton::Y);
            if (remove) {
                auto* button = doc.find("delete-" + doc.focused()->name());
                if (button && button->on_click) button->on_click(*button);
            }
        }
        if (auto action = std::exchange(page->action, {})) action();
        if (!page->refresh(doc)) {
            page->stack.pop();
            page->notice("jage.save.failed");
            return;
        }
        if (page->showing != (page->indicator > 0)) {
            page->showing = page->indicator > 0;
            if (page->showing) doc.find("icon")->remove_inline_property("display");
            else doc.find("icon")->set_inline_property("display", "none");
            doc.find("status")->set_text(page->showing ? doc.localization()->localize("jage.save.saved") : "");
        }
    };
    screen.completed = [page] {
        page->open = false;
        if (page->game.closed) page->game.closed();
    };
    return stack.present(std::move(screen));
}
}  // namespace

bool open_saves(MenuStack& stack, SaveSystem& saves, SaveMenuGame game, SavePage page) {
    return present(stack, [&saves](const auto& visit) { visit(saves); return true; }, std::move(game), page);
}

bool open_saves(MenuStack& stack, std::uint64_t store, SaveMenuGame game, SavePage page) {
    return present(stack, [store](const auto& visit) { return visit_saves(store, visit); }, std::move(game), page);
}
}  // namespace jage::framework
