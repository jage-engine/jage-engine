#pragma once
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "jage/editor/session.hpp"
#include "jage/scene/commands.hpp"

namespace jage::editor {

// Edits of other open documents that belong to one undo step of a document: they go back and forth with it.
class DocumentsStep final : public scene::UndoEffect {
public:
    struct Part {
        std::string document;
        scene::Command forward;
        scene::Command inverse;
    };
    DocumentsStep(Session& s, std::vector<Part> parts) : s_(s), parts_(std::move(parts)) {}

    bool undo(std::string& error) override { return run(false, error); }
    bool redo(std::string& error) override { return run(true, error); }
    std::size_t bytes() const noexcept override {
        std::size_t all = 0;
        for (const Part& p : parts_) all += p.document.size() + scene::held_bytes(p.forward) + scene::held_bytes(p.inverse);
        return all;
    }

private:
    bool run(bool forward, std::string& error) {
        for (const Part& p : parts_) {
            OpenDocument* d = s_.document(p.document);
            if (d == nullptr) { s_.log(core::Severity::Warning, "editor", p.document + " was closed since this step: its part of it stays as the file has it"); continue; }
            const scene::Result r = scene::apply(*d->doc, forward ? p.forward : p.inverse);
            if (!r.ok) { error = p.document + ": " + r.reason; return false; }
            s_.mark_unsaved(*d);
            ++d->revision;
            if (d->doc->is_prefab()) {
                const scene::DocumentEntry* entry = s_.project() != nullptr ? s_.project()->document(d->name) : nullptr;
                s_.touch_prefabs(entry != nullptr ? std::string_view(entry->path) : std::string_view{});
            }
        }
        return true;
    }

    Session& s_;
    std::vector<Part> parts_;
};

}  // namespace jage::editor
