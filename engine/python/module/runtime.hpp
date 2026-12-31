#pragma once
// Shared by the generated binding source and the runtime bindings; compiled with exceptions and RTTI.
#include <nanobind/nanobind.h>
#include <nanobind/stl/array.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/string_view.h>
#include <nanobind/stl/vector.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/python/bindings.hpp"
#include "jage/schema/schema.hpp"

namespace jage::python {

namespace nb = nanobind;

struct ValueTypeOps {
    std::uint64_t hash = 0;
    std::uint64_t layout = 0;  // generated layout_hash, checked against the registry when the module loads
    nb::handle cls;
    nb::object (*to_python)(const void* raw) = nullptr;           // a new instance from a constructed value
    bool (*from_python)(nb::handle value, void* raw) = nullptr;
};
void register_value_type(const ValueTypeOps& ops);
[[nodiscard]] const ValueTypeOps* find_value_type(std::uint64_t hash) noexcept;
[[nodiscard]] const ValueTypeOps& value_type_ops(const schema::Type& t);  // raises when the type has no generated class

class RawValue {
public:
    explicit RawValue(const schema::Type& t);
    ~RawValue();
    RawValue(const RawValue&) = delete;
    RawValue& operator=(const RawValue&) = delete;
    [[nodiscard]] void* data() noexcept { return data_; }
    [[nodiscard]] const schema::Type& type() const noexcept { return type_; }
private:
    const schema::Type& type_;
    std::unique_ptr<std::uint8_t[]> block_;
    void* data_ = nullptr;
};

[[nodiscard]] nb::object value_to_dict(const schema::Type& t, const void* raw);
void value_from_dict(const schema::Type& t, nb::handle data, void* raw);  // raises ValueError with every issue

// Helpers of the generated loaders.
[[nodiscard]] std::int64_t read_int(const std::uint8_t* p, std::uint32_t size, bool is_signed) noexcept;
void write_int(std::uint8_t* p, std::uint32_t size, std::int64_t v) noexcept;
[[nodiscard]] const schema::Field& field_of(std::uint64_t type_hash, std::string_view name);
// Cached buffer field lookup that rebinds whenever its owning schema type's revision advances.
struct CachedField {
    std::uint64_t type_hash = 0;
    std::string_view name;
    std::uint64_t revision = 0;
    const schema::Field* field = nullptr;
    [[nodiscard]] schema::Field get();  // a copy read inside a schema read scope: value classes run on any Python thread
};
[[nodiscard]] const std::uint8_t* defaults_of(std::uint64_t type_hash);
[[nodiscard]] std::string string_text(std::uint64_t hash);
[[nodiscard]] std::uint64_t string_hash(std::string_view text);
[[nodiscard]] nb::module_ module_namespace(nb::module_& root, std::string_view module);

template <typename E>
void load_buffer(const std::uint8_t* raw_field, const schema::Field& f, std::vector<E>& out, void (*elem)(const std::uint8_t*, E&)) {
    const std::size_t n = f.buffer_size(raw_field);
    const auto* data = static_cast<const std::uint8_t*>(f.buffer_data(const_cast<std::uint8_t*>(raw_field)));
    out.assign(n, E{});
    for (std::size_t i = 0; i < n; ++i) elem(data + i * f.element_size, out[i]);
}
template <typename E>
void store_buffer(const std::vector<E>& in, std::uint8_t* raw_field, const schema::Field& f, void (*elem)(const E&, std::uint8_t*)) {
    f.buffer_resize(raw_field, in.size());
    auto* data = static_cast<std::uint8_t*>(f.buffer_data(raw_field));
    for (std::size_t i = 0; i < in.size(); ++i) elem(in[i], data + i * f.element_size);
}

template <typename M>
struct ValueFns {
    static inline void (*load)(const std::uint8_t*, M&) = nullptr;
    static inline void (*store)(const M&, std::uint8_t*) = nullptr;
    static inline std::uint64_t hash = 0;
};
template <typename M>
nb::object value_to_python(const void* raw) {
    M m{};
    ValueFns<M>::load(static_cast<const std::uint8_t*>(raw), m);
    return nb::cast(std::move(m));
}
template <typename M>
bool value_from_python(nb::handle h, void* raw) {
    M* m = nullptr;
    if (!nb::try_cast<M*>(h, m, false) || m == nullptr) return false;
    ValueFns<M>::store(*m, static_cast<std::uint8_t*>(raw));
    return true;
}
void finish_value_class(nb::handle cls, const schema::Type& t);
template <typename M>
void bind_value_type(nb::class_<M>& c, std::uint64_t hash, std::uint64_t layout, void (*load)(const std::uint8_t*, M&),
                     void (*store)(const M&, std::uint8_t*)) {
    ValueFns<M>::load = load;
    ValueFns<M>::store = store;
    ValueFns<M>::hash = hash;
    const schema::ReadScope read("python");
    const schema::Type* t = schema::find_type(hash);
    register_value_type(ValueTypeOps{hash, layout, c, &value_to_python<M>, &value_from_python<M>});
    c.def("to_dict", [](const M& self) {
        const schema::ReadScope read("python");
        const schema::Type& st = *schema::find_type(ValueFns<M>::hash);
        RawValue raw(st);
        ValueFns<M>::store(self, static_cast<std::uint8_t*>(raw.data()));
        return value_to_dict(st, raw.data());
    }, "The value as the document JSON form (schema::to_json): fields in schema order, enums by name.");
    c.def_static("from_dict", [](nb::handle data) {
        const schema::ReadScope read("python");
        const schema::Type& st = *schema::find_type(ValueFns<M>::hash);
        RawValue raw(st);
        value_from_dict(st, data, raw.data());
        M m{};
        ValueFns<M>::load(static_cast<const std::uint8_t*>(raw.data()), m);
        return m;
    }, nb::arg("data"), "A value from the document JSON form, migrated and validated like a scene file (schema::from_json).");
    c.def("__copy__", [](const M& self) { return M(self); });
    c.def("__deepcopy__", [](const M& self, nb::handle) { return M(self); }, nb::arg("memo"));
    if (t != nullptr) finish_value_class(c, *t);
}

[[nodiscard]] nb::object run_cli(std::string_view command, nb::args args);

}  // namespace jage::python

namespace jage::python::generated {
void register_all(nanobind::module_& m);
}  // namespace jage::python::generated
