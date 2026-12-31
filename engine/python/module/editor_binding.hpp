#pragma once
#include <memory>

#include "runtime.hpp"
#include "jage/editor/session.hpp"

namespace jage::python {

struct PySession {
    std::unique_ptr<editor::Session> session;
};

// Unknown or missing parameters raise TypeError, refusals JageError.
[[nodiscard]] nb::object run_editor(PySession& s, std::string_view command, nb::kwargs params);

}  // namespace jage::python
