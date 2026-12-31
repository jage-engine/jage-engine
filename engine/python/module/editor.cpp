#include "editor_binding.hpp"
#include "jage/editor/commands.hpp"
#include "jage/platform/file.hpp"
#include "jage/python/generator.hpp"
#include "state.hpp"

namespace jage::python {

namespace {
// The jage of the build this module belongs to (<build>/python/jage/_jage.*, the program in <build>/cli): what a package command starts.
std::string jage_beside_module() {
    const std::string module = nb::cast<std::string>(nb::str(nb::getattr(nb::module_::import_("jage._jage"), "__file__")));
    const std::string build(platform::parent_path(platform::parent_path(platform::parent_path(module))));
#if defined(_WIN32)
    const std::string program = platform::join(build, "cli/jage.exe");
#else
    const std::string program = platform::join(build, "cli/jage");
#endif
    return platform::exists(program) && !platform::is_directory(program) ? program : std::string();
}
}  // namespace

nb::object run_editor(PySession& s, std::string_view command, nb::kwargs params) {
    enter_engine();
    if (s.session == nullptr) raise_error("jage: the session is closed");
    const editor::EditorCommand* c = editor::find_editor_command(command);
    if (c == nullptr) raise_value("jage: no editor command " + std::string(command));
    core::json::Object o;
    for (auto [k, v] : params) {
        const std::string key = nb::cast<std::string>(nb::str(k));
        const editor::CommandParam* param = nullptr;
        for (const editor::CommandParam& p : c->params)
            if (p.name == key || python_identifier(p.name) == key) param = &p;  // stubs name keyword parameters like "class_"
        if (param == nullptr) raise_type("jage: " + editor::undeclared_params(*c, core::json::Value(core::json::Object{{key, core::json::Value()}})));
        if (v.is_none()) continue;
        o.emplace_back(std::string(param->name), python_to_json(v));
    }
    for (const editor::CommandParam& p : c->params) {
        if (!p.required) continue;
        bool given = false;
        for (const auto& [k, v] : o) given = given || k == p.name;
        if (!given) raise_type("jage: editor command " + std::string(command) + " needs " + std::string(p.name));
    }
    const editor::CommandResult r = s.session->run(command, core::json::Value(std::move(o)));
    (void)flush_diagnostics();
    if (!r.ok) raise_error("jage: " + std::string(command) + ": " + r.error);
    return json_to_python(r.value);
}

void bind_editor(nb::module_& m) {
    using namespace nb::literals;
    nb::module_ ed = m.def_submodule("editor", "The editor commands as methods of Session (generated, manual chapter 20).");
    nb::class_<PySession>(ed, "Session", "An editor session without a window: every editor command as a method (generated from the registry).")
        .def("__init__", [](PySession* self, std::optional<std::string> project) {
            enter_engine();
            ensure_pool();
            new (self) PySession{std::make_unique<editor::Session>()};
            self->session->autosave_enabled = false;
            self->session->jage_program = jage_beside_module();
            if (project) {
                std::string error;
                if (!self->session->open_project(*project, error)) raise_error(error);
            }
        }, "project"_a = nb::none())
        .def("run", [](PySession& s, std::string_view command, nb::kwargs params) { return run_editor(s, command, params); }, "command"_a, "params"_a,
             "Runs an editor command by name with keyword parameters.")
        .def("save_all", [](PySession& s) {
            enter_engine();
            std::string error;
            if (s.session == nullptr || !s.session->save_all(error)) raise_error(error.empty() ? "jage: the session is closed" : error);
        }, "Saves what the commands changed (jage edit does after each command).")
        .def("close", [](PySession& s) { enter_engine(); s.session.reset(); })
        .def_prop_ro("project", [](PySession& s) { return s.session != nullptr ? s.session->project_folder() : std::string(); });
}

}  // namespace jage::python
