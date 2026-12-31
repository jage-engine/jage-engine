#include <algorithm>
#include <cstdlib>
#include <utility>
#include <vector>

#include "runtime.hpp"
#include "jage/platform/process.hpp"
#include "jage/python/bindings.hpp"
#include "jage/python/layout.hpp"
#include "state.hpp"

namespace jage::python {

namespace {

std::vector<std::pair<std::string_view, BindingsFn>>& bindings_registry() {
    static std::vector<std::pair<std::string_view, BindingsFn>> r;
    return r;
}

void bind_values(nb::module_& m) {
    using namespace nb::literals;
    {
        nb::class_<schema::Vec2> c(m, "Vec2", "Two float32 (schema kind Vec2).");
        c.def("__init__", [](schema::Vec2* v, float x, float y) { new (v) schema::Vec2{x, y}; }, "x"_a = 0.0f, "y"_a = 0.0f)
            .def_rw("x", &schema::Vec2::x).def_rw("y", &schema::Vec2::y);
    }
    {
        nb::class_<schema::Vec3> c(m, "Vec3", "Three float32 (schema kind Vec3).");
        c.def("__init__", [](schema::Vec3* v, float x, float y, float z) { new (v) schema::Vec3{x, y, z}; }, "x"_a = 0.0f, "y"_a = 0.0f, "z"_a = 0.0f)
            .def_rw("x", &schema::Vec3::x).def_rw("y", &schema::Vec3::y).def_rw("z", &schema::Vec3::z);
    }
    {
        nb::class_<schema::Vec4> c(m, "Vec4", "Four float32 (schema kind Vec4).");
        c.def("__init__", [](schema::Vec4* v, float x, float y, float z, float w) { new (v) schema::Vec4{x, y, z, w}; }, "x"_a = 0.0f, "y"_a = 0.0f, "z"_a = 0.0f, "w"_a = 0.0f)
            .def_rw("x", &schema::Vec4::x).def_rw("y", &schema::Vec4::y).def_rw("z", &schema::Vec4::z).def_rw("w", &schema::Vec4::w);
    }
    {
        nb::class_<schema::Quat> c(m, "Quat", "A float32 quaternion x, y, z, w (schema kind Quat), identity by default.");
        c.def("__init__", [](schema::Quat* v, float x, float y, float z, float w) { new (v) schema::Quat{x, y, z, w}; }, "x"_a = 0.0f, "y"_a = 0.0f, "z"_a = 0.0f, "w"_a = 1.0f)
            .def_rw("x", &schema::Quat::x).def_rw("y", &schema::Quat::y).def_rw("z", &schema::Quat::z).def_rw("w", &schema::Quat::w);
    }
    {
        nb::class_<schema::Color> c(m, "Color", "A float32 colour r, g, b, a (schema kind Color), white by default.");
        c.def("__init__", [](schema::Color* v, float r, float g, float b, float a) { new (v) schema::Color{r, g, b, a}; }, "r"_a = 1.0f, "g"_a = 1.0f, "b"_a = 1.0f, "a"_a = 1.0f)
            .def_rw("r", &schema::Color::r).def_rw("g", &schema::Color::g).def_rw("b", &schema::Color::b).def_rw("a", &schema::Color::a);
    }
    {
        nb::class_<core::Vec3d> c(m, "Vec3d", "Three float64 (schema kind Vec3d; world positions in ECEF metres, manual chapter 18).");
        c.def("__init__", [](core::Vec3d* v, double x, double y, double z) { new (v) core::Vec3d{x, y, z}; }, "x"_a = 0.0, "y"_a = 0.0, "z"_a = 0.0)
            .def_rw("x", &core::Vec3d::x).def_rw("y", &core::Vec3d::y).def_rw("z", &core::Vec3d::z);
    }
    {
        nb::class_<core::Quatd> c(m, "Quatd", "A float64 quaternion x, y, z, w (schema kind Quatd), identity by default.");
        c.def("__init__", [](core::Quatd* v, double x, double y, double z, double w) { new (v) core::Quatd{x, y, z, w}; }, "x"_a = 0.0, "y"_a = 0.0, "z"_a = 0.0, "w"_a = 1.0)
            .def_rw("x", &core::Quatd::x).def_rw("y", &core::Quatd::y).def_rw("z", &core::Quatd::z).def_rw("w", &core::Quatd::w);
    }
    // iteration, equality and repr for every value class above, from its fields
    for (const char* name : {"Vec2", "Vec3", "Vec4", "Quat", "Color", "Vec3d", "Quatd"}) {
        nb::object cls = m.attr(name);
        const bool rgba = std::string_view(name) == "Color";
        nb::list fields;
        const std::string_view n(name);
        const int lanes = n == "Vec2" ? 2 : (n == "Vec3" || n == "Vec3d") ? 3 : 4;
        for (int i = 0; i < lanes; ++i) fields.append(nb::str(rgba ? &"rgba"[i] : &"xyzw"[i], 1));
        cls.attr("_fields") = nb::tuple(fields);
        cls.attr("__iter__") = nb::cpp_function([](nb::handle self) {
            nb::list l;
            for (nb::handle f : self.type().attr("_fields")) l.append(self.attr(f));
            return l.attr("__iter__")();
        }, nb::is_method());
        cls.attr("__eq__") = nb::cpp_function([](nb::handle a, nb::handle b) -> nb::object {
            if (!a.type().is(b.type())) return nb::borrow(Py_NotImplemented);
            return nb::bool_(nb::tuple(a).equal(nb::tuple(b)));
        }, nb::is_method());
        cls.attr("__repr__") = nb::cpp_function([](nb::handle self) {
            return nb::str("{}{}").format(nb::getattr(self.type(), "__name__"), nb::tuple(self));
        }, nb::is_method());
    }
}

void check_layouts() {
    for (const schema::Type* t : schema::types()) {
        const ValueTypeOps* ops = find_value_type(t->hash);
        if (ops == nullptr) continue;
        if (ops->layout != layout_hash(*t))
            throw nb::import_error(("jage: the generated bindings of " + std::string(t->name) +
                                    " do not match the registry's layout; rebuild the module (jage python regenerates them)").c_str());
    }
}

// NumPy is the package's dependency, not the module's: the dtypes are set when the package installs its array factory.
void assign_dtypes() {
    for (const schema::Type* t : schema::types())
        if (const ValueTypeOps* ops = find_value_type(t->hash)) ops->cls.attr("dtype") = dtype_of(*t);
}

}  // namespace

BindingsRegistration::BindingsRegistration(std::string_view module, BindingsFn fn) noexcept {
    auto& r = bindings_registry();
    r.emplace_back(module, fn);
    std::sort(r.begin(), r.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
}

void run_bindings(nb::module_& root) {
    for (const auto& [name, fn] : bindings_registry()) {
        nb::module_ ns = module_namespace(root, name);
        fn(root, ns);
    }
}

}  // namespace jage::python

NB_MODULE(_jage, m) {
    using namespace jage::python;
    m.doc() = "JAGE's Python surface (manual chapter 20): worlds, simulations, zero-copy views, snapshots, random streams, "
              "the generated schema types (types), the CLI (cli), the editor commands (editor) and the render settings (render).";
    install_engine_thread();
    // Exports alive at interpreter exit are not binding leaks; JAGE_PYTHON_LEAK_WARNINGS=1 shows them.
    nb::set_leak_warnings(std::getenv("JAGE_PYTHON_LEAK_WARNINGS") != nullptr);
    nb::object runtime_error = nb::module_::import_("builtins").attr("RuntimeError");
    errors().jage_error = nb::steal(PyErr_NewException("jage._jage.JageError", runtime_error.ptr(), nullptr));
    errors().stale_view = nb::steal(PyErr_NewException("jage._jage.StaleViewError", errors().jage_error.ptr(), nullptr));
    errors().thread_error = nb::steal(PyErr_NewException("jage._jage.ThreadError", errors().jage_error.ptr(), nullptr));
    m.attr("JageError") = errors().jage_error;
    m.attr("StaleViewError") = errors().stale_view;
    m.attr("ThreadError") = errors().thread_error;

    bind_values(m);
    bind_editor(m);
    bind_render(m);
    generated::register_all(m);
    bind_cli(m);
    bind_world(m);
    bind_sim(m);
    bind_record(m);
    run_bindings(m);
    check_layouts();
    m.def("_install_array_factory", [](nb::object f) {
        set_array_factory(std::move(f));
        assign_dtypes();
    }, nb::arg("factory"));
    m.def("_flush_diagnostics", []() { return flush_diagnostics(); });
    nb::module_::import_("atexit").attr("register")(nb::cpp_function([]() { release_python_statics(); }));
}
