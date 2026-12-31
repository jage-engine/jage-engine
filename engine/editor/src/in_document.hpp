// The scope that works in one open document, whichever a person has active meanwhile.
#pragma once
#include <string>

#include "jage/editor/session.hpp"

namespace jage::editor {

// While it lives a document is the active one; then the person's is again, with its selection.
class InDocument {
public:
    InDocument(Session& s, const std::string& name) : s_(s), was_(s.selection_mark()) { s_.set_active(name); }
    ~InDocument() {
        if (s_.selection_mark().document == was_.document) return;
        s_.set_active(was_.document);
        s_.select(was_.ids, was_.primary);
    }
    InDocument(const InDocument&) = delete;
    InDocument& operator=(const InDocument&) = delete;
private:
    Session& s_;
    SelectionMark was_;
};

}  // namespace jage::editor
