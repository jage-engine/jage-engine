#include <algorithm>
#include <cmath>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "runtime.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "state.hpp"

namespace jage::python {


void raise_error(std::string_view message) {
    nb::handle cls = errors().jage_error;
    PyErr_SetString(cls.ptr(), std::string(message).c_str());
    throw nb::python_error();
}
void raise_stale(std::string_view message) {
    PyErr_SetString(errors().stale_view.ptr(), std::string(message).c_str());
    throw nb::python_error();
}
void raise_type(std::string_view message) { throw nb::type_error(std::string(message).c_str()); }
void raise_value(std::string_view message) { throw nb::value_error(std::string(message).c_str()); }

Errors& errors() {
    static Errors e;
    return e;
}


namespace {

struct Pending {
    core::Severity severity;
    std::string subsystem, message;
};
std::mutex g_diag_mutex;
std::vector<Pending> g_diagnostics;
std::thread::id g_engine_thread;

void sink(const core::Diagnostic& d, void*) {
    // Any thread, possibly without the GIL: queue only.
    const std::lock_guard<std::mutex> lock(g_diag_mutex);
    if (g_diagnostics.size() < 10000) g_diagnostics.push_back(Pending{d.severity, std::string(d.subsystem), std::string(d.message)});
}

}  // namespace

bool on_engine_thread() noexcept { return std::this_thread::get_id() == g_engine_thread; }

void install_engine_thread() {
    g_engine_thread = std::this_thread::get_id();
    core::set_diagnostic_sink(&sink, nullptr);
}

void enter_engine() {
    if (std::this_thread::get_id() != g_engine_thread) {
        PyErr_SetString(errors().thread_error.ptr(),
                        "jage: engine calls run on the thread that imported the module (the job pool's main thread, manual chapter 20 \"Threads\")");
        throw nb::python_error();
    }
    (void)flush_diagnostics();
}

std::string flush_diagnostics() {
    std::vector<Pending> batch;
    {
        const std::lock_guard<std::mutex> lock(g_diag_mutex);
        batch.swap(g_diagnostics);
    }
    if (batch.empty()) return {};
    std::string errors_text;
    nb::object logger = nb::module_::import_("logging").attr("getLogger")("jage");
    for (const Pending& p : batch) {
        int level = 20;
        switch (p.severity) {
            case core::Severity::Trace: level = 10; break;
            case core::Severity::Info: level = 20; break;
            case core::Severity::Warning: level = 30; break;
            case core::Severity::Error: level = 40; break;
            case core::Severity::Fatal: level = 50; break;
        }
        if (p.severity >= core::Severity::Error) errors_text += (errors_text.empty() ? "" : "; ") + p.subsystem + ": " + p.message;
        logger.attr("log")(level, "%s: %s", p.subsystem, p.message);
    }
    return errors_text;
}

void ensure_pool(unsigned workers) {
    if (jobs::started()) return;
    jobs::start(workers);
}


namespace {
std::unordered_map<std::uint64_t, ValueTypeOps>& value_types() {
    static std::unordered_map<std::uint64_t, ValueTypeOps> r;
    return r;
}
}  // namespace

std::unordered_map<const void*, const schema::Type*>& class_types() {
    static std::unordered_map<const void*, const schema::Type*> r;
    return r;
}

void register_value_type(const ValueTypeOps& ops) {
    value_types()[ops.hash] = ops;
    if (const schema::Type* t = schema::find_type(ops.hash)) class_types()[ops.cls.ptr()] = t;
}

const ValueTypeOps* find_value_type(std::uint64_t hash) noexcept {
    const auto it = value_types().find(hash);
    return it == value_types().end() ? nullptr : &it->second;
}

const schema::Type& schema_type_of(nb::handle h) {
    if (const auto it = class_types().find(h.ptr()); it != class_types().end()) return *it->second;
    if (nb::isinstance<nb::str>(h)) {
        const std::string name = nb::cast<std::string>(h);
        const schema::Type* t = schema::find_type(std::string_view(name));
        if (t == nullptr) raise_type("jage: no schema type named " + name);
        return *t;
    }
    if (nb::hasattr(h, "schema_hash")) {
        const auto hash = nb::cast<std::uint64_t>(h.attr("schema_hash"));
        const schema::Type* t = schema::find_type(hash);
        if (t != nullptr) return *t;
    }
    raise_type("jage: expected a schema type (a class of jage.types or a type name), got " + nb::cast<std::string>(nb::repr(h)));
}

const ValueTypeOps& value_type_ops(const schema::Type& t) {
    const ValueTypeOps* ops = find_value_type(t.hash);
    if (ops == nullptr) raise_type("jage: schema type " + std::string(t.name) + " has no generated class");
    return *ops;
}

nb::object value_of(std::string_view type_name, const void* raw) {
    const schema::Type* t = schema::find_type(type_name);
    if (t == nullptr) raise_error("jage: schema type " + std::string(type_name) + " is not registered");
    return value_type_ops(*t).to_python(raw);
}

RawValue::RawValue(const schema::Type& t) : type_(t) {
    const std::size_t align = std::max<std::size_t>(t.align, 16);
    block_.reset(new std::uint8_t[t.size + align]);
    auto at = reinterpret_cast<std::uintptr_t>(block_.get());
    at = (at + align - 1) / align * align;
    data_ = reinterpret_cast<void*>(at);
    if (t.copy != nullptr && t.defaults != nullptr) t.copy(data_, t.defaults);
    else if (t.defaults != nullptr) std::memcpy(data_, t.defaults, t.size);
    else std::memset(data_, 0, t.size);
}
RawValue::~RawValue() {
    if (type_.destroy != nullptr && type_.defaults != nullptr) type_.destroy(data_);
}


nb::object json_to_python(const core::json::Value& v) {
    using core::json::Type;
    switch (v.type()) {
        case Type::Null: return nb::none();
        case Type::Bool: return nb::bool_(v.as_bool());
        case Type::Int: return v.is_unsigned_int() ? nb::int_(v.as_uint()) : nb::int_(v.as_int());
        case Type::Double: return nb::float_(v.as_double());
        case Type::String: return nb::str(v.as_string().c_str(), v.as_string().size());
        case Type::Array: {
            nb::list l;
            for (const core::json::Value& e : v.as_array()) l.append(json_to_python(e));
            return l;
        }
        case Type::Object: {
            nb::dict d;
            for (const auto& [k, e] : v.as_object()) d[nb::str(k.c_str(), k.size())] = json_to_python(e);
            return d;
        }
    }
    return nb::none();
}

core::json::Value python_to_json(nb::handle h) {
    if (h.is_none()) return core::json::Value();
    if (nb::isinstance<nb::bool_>(h)) return core::json::Value(nb::cast<bool>(h));
    if (nb::isinstance<nb::int_>(h)) {
        std::int64_t i = 0;
        if (nb::try_cast<std::int64_t>(h, i)) return core::json::Value(i);
        return core::json::Value(nb::cast<std::uint64_t>(h));
    }
    if (nb::isinstance<nb::float_>(h)) return core::json::Value(nb::cast<double>(h));
    if (nb::isinstance<nb::str>(h)) return core::json::Value(nb::cast<std::string>(h));
    if (nb::isinstance<nb::dict>(h)) {
        core::json::Object o;
        for (auto [k, v] : nb::borrow<nb::dict>(h)) o.emplace_back(nb::cast<std::string>(nb::str(k)), python_to_json(v));
        return core::json::Value(std::move(o));
    }
    if (nb::isinstance<nb::list>(h) || nb::isinstance<nb::tuple>(h)) {
        core::json::Array a;
        for (nb::handle e : h) a.push_back(python_to_json(e));
        return core::json::Value(std::move(a));
    }
    if (nb::hasattr(h, "to_dict")) return python_to_json(h.attr("to_dict")());
    if (nb::hasattr(h, "__float__")) return core::json::Value(nb::cast<double>(h.attr("__float__")()));
    raise_type("jage: cannot convert " + nb::cast<std::string>(nb::repr(h)) + " to JSON");
}

nb::object value_to_dict(const schema::Type& t, const void* raw) { return json_to_python(schema::to_json(t, raw)); }

void value_from_dict(const schema::Type& t, nb::handle data, void* raw) {
    std::vector<schema::Issue> issues;
    const bool ok = schema::from_json(t, python_to_json(data), raw, issues);
    std::string text;
    for (const schema::Issue& i : issues)
        if (i.error) text += (text.empty() ? "" : "; ") + i.type + (i.field.empty() ? "" : "." + i.field) + ": " + i.message;
    if (!ok) raise_value("jage: " + std::string(t.name) + ": " + text);
}

void finish_value_class(nb::handle cls, const schema::Type& t) {
    cls.attr("schema_name") = nb::str(t.name.data(), t.name.size());
    cls.attr("schema_hash") = nb::int_(t.hash);
    cls.attr("schema_version") = nb::int_(t.version);
    cls.attr("schema_module") = nb::str(t.module.data(), t.module.size());
    cls.attr("is_component") = nb::bool_(t.is_component);
    cls.attr("internal") = nb::bool_(t.internal);
    cls.attr("__eq__") = nb::cpp_function([](nb::handle a, nb::handle b) -> nb::object {
        if (!a.type().is(b.type())) return nb::borrow(Py_NotImplemented);
        return nb::bool_(a.attr("to_dict")().equal(b.attr("to_dict")()));
    }, nb::is_method());
    cls.attr("__repr__") = nb::cpp_function([](nb::handle self) {
        return nb::str("{}({})").format(nb::getattr(self.type(), "__name__"), self.attr("to_dict")());
    }, nb::is_method());
}


std::int64_t read_int(const std::uint8_t* p, std::uint32_t size, bool is_signed) noexcept {
    switch (size) {
        case 1: { std::uint8_t v; std::memcpy(&v, p, 1); return is_signed ? static_cast<std::int8_t>(v) : static_cast<std::int64_t>(v); }
        case 2: { std::uint16_t v; std::memcpy(&v, p, 2); return is_signed ? static_cast<std::int16_t>(v) : static_cast<std::int64_t>(v); }
        case 4: { std::uint32_t v; std::memcpy(&v, p, 4); return is_signed ? static_cast<std::int32_t>(v) : static_cast<std::int64_t>(v); }
        default: { std::int64_t v; std::memcpy(&v, p, 8); return v; }
    }
}

void write_int(std::uint8_t* p, std::uint32_t size, std::int64_t v) noexcept {
    switch (size) {
        case 1: { const auto x = static_cast<std::uint8_t>(v); std::memcpy(p, &x, 1); break; }
        case 2: { const auto x = static_cast<std::uint16_t>(v); std::memcpy(p, &x, 2); break; }
        case 4: { const auto x = static_cast<std::uint32_t>(v); std::memcpy(p, &x, 4); break; }
        default: std::memcpy(p, &v, 8); break;
    }
}

const schema::Field& field_of(std::uint64_t type_hash, std::string_view name) {
    const schema::Type* t = schema::find_type(type_hash);
    if (t != nullptr)
        for (const schema::Field& f : t->fields)
            if (f.name == name) return f;
    raise_error("jage: the generated bindings name a field the registry lacks: " + std::string(name));
}

schema::Field CachedField::get() {
    const schema::ReadScope read("python");
    const schema::Type* t = schema::find_type(type_hash);
    if (t != nullptr && field != nullptr && revision == t->revision) return *field;
    const schema::Field& f = field_of(type_hash, name);
    field = &f;
    revision = t != nullptr ? t->revision : 0;
    return f;
}

const std::uint8_t* defaults_of(std::uint64_t type_hash) {
    const schema::Type* t = schema::find_type(type_hash);
    if (t == nullptr || t->defaults == nullptr) raise_error("jage: no defaults for a generated type");
    return static_cast<const std::uint8_t*>(t->defaults);
}

std::string string_text(std::uint64_t hash) {
    const std::string_view s = schema::intern_text(schema::StringId{hash});
    return std::string(s);
}

std::uint64_t string_hash(std::string_view text) { return text.empty() ? 0 : schema::intern(text).hash; }

nb::module_ module_namespace(nb::module_& root, std::string_view module) {
    nb::module_ modules = nb::borrow<nb::module_>(root.attr("modules"));
    const std::string name(module);
    if (nb::hasattr(modules, name.c_str())) return nb::borrow<nb::module_>(modules.attr(name.c_str()));
    return modules.def_submodule(name.c_str(), ("The schema types of module " + name + " (generated, manual chapter 20 \"Modules\").").c_str());
}

}  // namespace jage::python
