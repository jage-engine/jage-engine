#include "jage/python/generator.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/docs.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/python/layout.hpp"
#include "jage/schema/schema.hpp"

namespace jage::python {
namespace {

using schema::Field;
using schema::Kind;
using schema::Type;

constexpr std::string_view kRuntimeStubs =
#include "runtime_stubs.inc"
    ;

std::vector<GeneratorExtension>& extension_registry() {
    static std::vector<GeneratorExtension> r;
    return r;
}

constexpr std::string_view kKeywords[] = {"False", "None", "True", "and", "as", "assert", "async", "await", "break", "class",
                                          "continue", "def", "del", "elif", "else", "except", "finally", "for", "from",
                                          "global", "if", "import", "in", "is", "lambda", "nonlocal", "not", "or", "pass",
                                          "raise", "return", "try", "while", "with", "yield"};

std::string hex64(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%016llx", static_cast<unsigned long long>(v));
    return b;
}

bool is_enum(const Type& t) { return t.defaults == nullptr && t.fields.empty() && !t.is_component; }

const Type* nested(std::uint64_t hash) { return hash == 0 ? nullptr : schema::find_type(hash); }

bool bindable_kind(Kind kind, std::uint64_t type) {
    if (kind == Kind::Struct) { const Type* n = nested(type); return n != nullptr && !is_enum(*n); }
    if (kind == Kind::Buffer) return false;  // a buffer of buffers has no schema form
    return true;
}
bool bindable(const Field& f) {
    if (f.kind == Kind::Buffer) return f.count == 1 && bindable_kind(f.element, f.type);
    return bindable_kind(f.kind, f.type);
}

bool enum_signed(std::uint64_t hash) {
    const Type* e = nested(hash);
    if (e == nullptr) return true;
    for (const auto& entry : e->enum_entries)
        if (entry.value < 0) return true;
    return false;
}

std::string cpp_scalar(Kind kind, std::uint64_t type) {
    switch (kind) {
        case Kind::Bool: return "bool";
        case Kind::I8: return "std::int8_t";
        case Kind::I16: return "std::int16_t";
        case Kind::I32: return "std::int32_t";
        case Kind::I64: return "std::int64_t";
        case Kind::U8: return "std::uint8_t";
        case Kind::U16: return "std::uint16_t";
        case Kind::U32: return "std::uint32_t";
        case Kind::U64: return "std::uint64_t";
        case Kind::F32: return "float";
        case Kind::F64: return "double";
        case Kind::Vec2: return "::jage::schema::Vec2";
        case Kind::Vec3: return "::jage::schema::Vec3";
        case Kind::Vec4: return "::jage::schema::Vec4";
        case Kind::Quat: return "::jage::schema::Quat";
        case Kind::Color: return "::jage::schema::Color";
        case Kind::Vec3d: return "::jage::core::Vec3d";
        case Kind::Quatd: return "::jage::core::Quatd";
        case Kind::StringId: case Kind::EntityRef: case Kind::AssetRef: case Kind::LocalizedString: case Kind::LocalizedAsset: return "std::uint64_t";
        case Kind::Enum: { const Type* e = nested(type); return e != nullptr ? "E_" + std::string(e->name) : "std::int64_t"; }
        case Kind::Struct: { const Type* n = nested(type); return n != nullptr ? "M_" + std::string(n->name) : "std::uint8_t"; }
        case Kind::Buffer: return "std::uint8_t";
    }
    return "std::uint8_t";
}

std::string cpp_field(const Field& f) {
    if (f.kind == Kind::Buffer) return "std::vector<" + cpp_scalar(f.element, f.type) + ">";
    const std::string s = cpp_scalar(f.kind, f.type);
    return f.count > 1 ? "std::array<" + s + ", " + std::to_string(f.count) + ">" : s;
}

std::string py_scalar(Kind kind, std::uint64_t type) {
    switch (kind) {
        case Kind::Bool: return "bool";
        case Kind::I8: case Kind::I16: case Kind::I32: case Kind::I64:
        case Kind::U8: case Kind::U16: case Kind::U32: case Kind::U64: return "int";
        case Kind::F32: case Kind::F64: return "float";
        case Kind::Vec2: return "Vec2";
        case Kind::Vec3: return "Vec3";
        case Kind::Vec4: return "Vec4";
        case Kind::Quat: return "Quat";
        case Kind::Color: return "Color";
        case Kind::Vec3d: return "Vec3d";
        case Kind::Quatd: return "Quatd";
        case Kind::StringId: case Kind::LocalizedString: case Kind::LocalizedAsset: return "str";
        case Kind::EntityRef: case Kind::AssetRef: return "int";
        case Kind::Enum: { const Type* e = nested(type); return e != nullptr ? std::string(e->name) : "int"; }
        case Kind::Struct: { const Type* n = nested(type); return n != nullptr ? std::string(n->name) : "Any"; }
        case Kind::Buffer: return "Any";
    }
    return "Any";
}

std::string py_field(const Field& f) {
    if (f.kind == Kind::Buffer) return "list[" + py_scalar(f.element, f.type) + "]";
    const std::string s = py_scalar(f.kind, f.type);
    return f.count > 1 ? "list[" + s + "]" : s;
}

std::string numpy_field(const Field& f) {
    std::string s;
    switch (f.kind) {
        case Kind::Bool: s = "bool"; break;
        case Kind::I8: s = "int8"; break;
        case Kind::I16: s = "int16"; break;
        case Kind::I32: s = "int32"; break;
        case Kind::I64: s = "int64"; break;
        case Kind::U8: s = "uint8"; break;
        case Kind::U16: s = "uint16"; break;
        case Kind::U32: s = "uint32"; break;
        case Kind::U64: s = "uint64"; break;
        case Kind::F32: s = "float32"; break;
        case Kind::F64: s = "float64"; break;
        case Kind::Vec2: s = "{x, y: float32}"; break;
        case Kind::Vec3: s = "{x, y, z: float32}"; break;
        case Kind::Vec4: case Kind::Quat: s = "{x, y, z, w: float32}"; break;
        case Kind::Color: s = "{r, g, b, a: float32}"; break;
        case Kind::Vec3d: s = "{x, y, z: float64}"; break;
        case Kind::Quatd: s = "{x, y, z, w: float64}"; break;
        case Kind::StringId: s = "uint64 (string hash)"; break;
        case Kind::LocalizedString: case Kind::LocalizedAsset: s = "uint64 (term key hash)"; break;
        case Kind::EntityRef: s = "uint64 (entity id)"; break;
        case Kind::AssetRef: s = "uint64 (asset id)"; break;
        case Kind::Enum: s = (enum_signed(f.type) ? "int" : "uint") + std::to_string(f.size * 8); break;
        case Kind::Struct: { const Type* n = nested(f.type); s = n != nullptr ? std::string(n->name) : "bytes"; break; }
        case Kind::Buffer: return "none (buffer)";
    }
    return f.count > 1 ? s + " x " + std::to_string(f.count) : s;
}

std::string escape_md(std::string_view s) {
    std::string r;
    for (const char c : s) {
        if (c == '|') r += "\\|";
        else if (c == '\n') r += ' ';
        else r += c;
    }
    return r;
}

// Nested structs first, then by name.
void visit(const Type* t, std::set<std::uint64_t>& seen, std::vector<const Type*>& order) {
    if (t == nullptr || is_enum(*t) || !seen.insert(t->hash).second) return;
    for (const Field& f : t->fields) {
        if (!bindable(f)) continue;
        if (f.kind == Kind::Struct || (f.kind == Kind::Buffer && f.element == Kind::Struct)) visit(nested(f.type), seen, order);
    }
    order.push_back(t);
}

struct Plan {
    std::vector<const Type*> enums;
    std::vector<const Type*> structs;
};

Plan plan() {
    Plan p;
    std::set<std::uint64_t> seen;
    for (const Type* t : schema::types()) {
        if (is_enum(*t)) { if (!t->enum_entries.empty()) p.enums.push_back(t); }
        else visit(t, seen, p.structs);
    }
    return p;
}

std::string module_identifier(std::string_view module) { return python_identifier(module); }


void emit_load_store(const Type& t, std::string& out) {
    const std::string name(t.name), hash = hex64(t.hash) + "ULL";
    std::string load = "void load_" + name + "([[maybe_unused]] const std::uint8_t* raw, [[maybe_unused]] M_" + name + "& m) {\n";
    std::string store = "void store_" + name + "([[maybe_unused]] const M_" + name + "& m, [[maybe_unused]] std::uint8_t* raw) {\n";
    for (const Field& f : t.fields) {
        if (!bindable(f)) continue;
        const std::string member = "m.f_" + std::string(f.name), off = std::to_string(f.offset), size = std::to_string(f.size);
        switch (f.kind) {
            case Kind::Enum: {
                const std::string e = cpp_scalar(f.kind, f.type), sg = enum_signed(f.type) ? "true" : "false";
                if (f.count > 1) {
                    load += "    for (std::size_t i = 0; i < " + std::to_string(f.count) + "; ++i) " + member + "[i] = static_cast<" + e +
                            ">(::jage::python::read_int(raw + " + off + " + i * " + size + ", " + size + ", " + sg + "));\n";
                    store += "    for (std::size_t i = 0; i < " + std::to_string(f.count) + "; ++i) ::jage::python::write_int(raw + " + off +
                             " + i * " + size + ", " + size + ", static_cast<std::int64_t>(" + member + "[i]));\n";
                } else {
                    load += "    " + member + " = static_cast<" + e + ">(::jage::python::read_int(raw + " + off + ", " + size + ", " + sg + "));\n";
                    store += "    ::jage::python::write_int(raw + " + off + ", " + size + ", static_cast<std::int64_t>(" + member + "));\n";
                }
                break;
            }
            case Kind::Struct: {
                const std::string n(nested(f.type)->name);
                if (f.count > 1) {
                    load += "    for (std::size_t i = 0; i < " + std::to_string(f.count) + "; ++i) load_" + n + "(raw + " + off + " + i * " + size + ", " + member + "[i]);\n";
                    store += "    for (std::size_t i = 0; i < " + std::to_string(f.count) + "; ++i) store_" + n + "(" + member + "[i], raw + " + off + " + i * " + size + ");\n";
                } else {
                    load += "    load_" + n + "(raw + " + off + ", " + member + ");\n";
                    store += "    store_" + n + "(" + member + ", raw + " + off + ");\n";
                }
                break;
            }
            case Kind::Buffer: {
                const std::string e = cpp_scalar(f.element, f.type), es = std::to_string(f.element_size);
                std::string eload, estore;
                if (f.element == Kind::Struct) {
                    const std::string n(nested(f.type)->name);
                    eload = "&load_" + n;
                    estore = "&store_" + n;
                } else if (f.element == Kind::Enum) {
                    const std::string sg = enum_signed(f.type) ? "true" : "false";
                    eload = "+[](const std::uint8_t* p, " + e + "& v) { v = static_cast<" + e + ">(::jage::python::read_int(p, " + es + ", " + sg + ")); }";
                    estore = "+[](const " + e + "& v, std::uint8_t* p) { ::jage::python::write_int(p, " + es + ", static_cast<std::int64_t>(v)); }";
                } else {
                    eload = "+[](const std::uint8_t* p, " + e + "& v) { std::memcpy(&v, p, " + es + "); }";
                    estore = "+[](const " + e + "& v, std::uint8_t* p) { std::memcpy(p, &v, " + es + "); }";
                }
                const std::string cache = "::jage::python::CachedField{" + hash + ", " + cpp_literal(f.name) + "}";
                load += "    { static ::jage::python::CachedField cf = " + cache + "; ::jage::python::load_buffer<" + e + ">(raw + " + off + ", cf.get(), " + member + ", " + eload + "); }\n";
                store += "    { static ::jage::python::CachedField cf = " + cache + "; ::jage::python::store_buffer<" + e + ">(" + member + ", raw + " + off + ", cf.get(), " + estore + "); }\n";
                break;
            }
            default: {
                const std::string bytes = std::to_string(static_cast<std::uint64_t>(f.size) * f.count);
                const std::string ptr = f.count > 1 ? member + ".data()" : "&" + member;
                load += "    std::memcpy(" + ptr + ", raw + " + off + ", " + bytes + ");\n";
                store += "    std::memcpy(raw + " + off + ", " + ptr + ", " + bytes + ");\n";
                break;
            }
        }
    }
    out += load + "}\n" + store + "}\n";
}

// StringId and the localisation term kinds are text in Python: a str converted to and from the 64-bit key hash.
bool is_text(Kind k) { return k == Kind::StringId || k == Kind::LocalizedString || k == Kind::LocalizedAsset; }

std::string arg_type(const Field& f) {
    if (is_text(f.kind) && f.count == 1) return "std::string";
    if (is_text(f.kind)) return "std::array<std::string, " + std::to_string(f.count) + ">";
    return cpp_field(f);
}

void emit_class(const Type& t, std::string& out) {
    const std::string name(t.name), hash = hex64(t.hash) + "ULL";
    std::string doc = std::string(t.is_component ? "Schema component " : t.is_event ? "Schema event " : "Schema struct ") + name + " (version " + std::to_string(t.version) +
                      ", " + std::to_string(t.size) + " bytes" + (t.module.empty() ? "" : ", module " + std::string(t.module)) + ").";
    out += "    {\n        nb::class_<M_" + name + "> c(types, " + cpp_literal(name) + ", " + cpp_literal(doc) + ");\n";
    // the constructor: every field as an optional keyword, the rest from the registry's defaults
    std::string params, names, body;
    for (const Field& f : t.fields) {
        if (!bindable(f)) continue;
        const std::string id = python_identifier(f.name), member = "self->f_" + std::string(f.name);
        params += ", std::optional<" + arg_type(f) + "> " + "a_" + std::string(f.name);
        names += ", nb::arg(" + cpp_literal(id) + ") = nb::none()";
        if (is_text(f.kind) && f.count == 1) body += "            if (a_" + std::string(f.name) + ") " + member + " = ::jage::python::string_hash(*a_" + std::string(f.name) + ");\n";
        else if (is_text(f.kind))
            body += "            if (a_" + std::string(f.name) + ") for (std::size_t i = 0; i < " + std::to_string(f.count) + "; ++i) " + member +
                    "[i] = ::jage::python::string_hash((*a_" + std::string(f.name) + ")[i]);\n";
        else body += "            if (a_" + std::string(f.name) + ") " + member + " = std::move(*a_" + std::string(f.name) + ");\n";
    }
    out += "        c.def(\"__init__\", [](M_" + name + "* self" + params + ") {\n            new (self) M_" + name + "();\n            {\n                const ::jage::schema::ReadScope read(\"python\");\n                load_" + name +
           "(::jage::python::defaults_of(" + hash + "), *self);\n            }\n" + body + "        }" + (names.empty() ? "" : ", nb::kw_only()" + names) + ");\n";
    for (const Field& f : t.fields) {
        if (!bindable(f)) continue;
        const std::string id = python_identifier(f.name), member = "f_" + std::string(f.name);
        const std::string fdoc = cpp_literal(f.doc);
        if (is_text(f.kind) && f.count == 1) {
            out += "        c.def_prop_rw(" + cpp_literal(id) + ", [](const M_" + name + "& s) { return ::jage::python::string_text(s." + member + "); }, [](M_" + name +
                   "& s, const std::string& v) { s." + member + " = ::jage::python::string_hash(v); }, " + fdoc + ");\n";
        } else if (is_text(f.kind)) {
            out += "        c.def_prop_rw(" + cpp_literal(id) + ", [](const M_" + name + "& s) { std::vector<std::string> r; for (const std::uint64_t h : s." + member +
                   ") r.push_back(::jage::python::string_text(h)); return r; }, [](M_" + name + "& s, const std::vector<std::string>& v) { for (std::size_t i = 0; i < s." + member +
                   ".size() && i < v.size(); ++i) s." + member + "[i] = ::jage::python::string_hash(v[i]); }, " + fdoc + ");\n";
        } else {
            out += "        c.def_rw(" + cpp_literal(id) + ", &M_" + name + "::" + member + ", " + fdoc + ");\n";
        }
    }
    out += "        ::jage::python::bind_value_type<M_" + name + ">(c, " + hash + ", " + hex64(layout_hash(t)) + "ULL, &load_" + name + ", &store_" + name + ");\n";
    if (!t.module.empty())
        out += "        ::jage::python::module_namespace(m, " + cpp_literal(module_identifier(t.module)) + ").attr(" + cpp_literal(name) + ") = c;\n";
    out += "    }\n";
}

// Two digits, so the units sort in the order register_all calls them.
std::string unit_tag(std::uint32_t u) {
    char b[16];
    std::snprintf(b, sizeof b, "%02u", static_cast<unsigned>(u));
    return b;
}
std::string unit_name(std::uint32_t u) { return "jage_generated_types_" + unit_tag(u) + ".cpp"; }
std::string unit_header_name(std::uint32_t u) { return "jage_generated_types_" + unit_tag(u) + ".hpp"; }

std::string cli_name(std::uint32_t f) { return "jage_generated_cli_" + unit_tag(f) + ".cpp"; }

std::string enum_text(const Type& e) {
    std::string out = "enum class E_" + std::string(e.name) + " : std::int64_t {";
    for (std::size_t i = 0; i < e.enum_entries.size(); ++i)
        out += std::string(i == 0 ? " " : ", ") + "v" + std::to_string(i) + " = " + std::to_string(e.enum_entries[i].value) + "LL";
    return out + " };\n";
}

std::string mirror_text(const Type& t) {
    std::string out = "struct M_" + std::string(t.name) + " {";
    bool any = false;
    for (const Field& f : t.fields) {
        if (!bindable(f)) continue;
        out += "\n    " + cpp_field(f) + " f_" + std::string(f.name) + "{};";
        any = true;
    }
    return out + (any ? "\n};\n" : "};\n");
}

std::string convert_decl_text(const Type& t) {
    const std::string name(t.name);
    return "void load_" + name + "(const std::uint8_t* raw, M_" + name + "& m);\nvoid store_" + name + "(const M_" + name + "& m, std::uint8_t* raw);\n";
}

// The nested struct types a mirror's fields name.
std::vector<const Type*> nested_structs(const Type& t) {
    std::vector<const Type*> r;
    for (const Field& f : t.fields)
        if (bindable(f) && (f.kind == Kind::Struct || (f.kind == Kind::Buffer && f.element == Kind::Struct)))
            if (const Type* n = nested(f.type); n != nullptr && !is_enum(*n)) r.push_back(n);
    return r;
}

// A unit's own header: the mirrors its structs need (theirs and their nested ones), the enums those name, the conversions it calls.
std::string unit_header(const Plan& p, const std::vector<const Type*>& own, const std::string& banner) {
    std::set<std::uint64_t> mirrors, converts, enums;
    std::vector<const Type*> stack(own.begin(), own.end());
    while (!stack.empty()) {
        const Type* t = stack.back();
        stack.pop_back();
        if (!mirrors.insert(t->hash).second) continue;
        for (const Field& f : t->fields)
            if (bindable(f) && (f.kind == Kind::Enum || (f.kind == Kind::Buffer && f.element == Kind::Enum))) enums.insert(f.type);
        for (const Type* n : nested_structs(*t)) stack.push_back(n);
    }
    for (const Type* t : own) {
        converts.insert(t->hash);
        for (const Type* n : nested_structs(*t)) converts.insert(n->hash);
    }
    std::string out = banner + "#pragma once\n#include \"jage_generated.hpp\"\n\nnamespace jage::python::generated {\n\n";
    for (const Type* e : p.enums)
        if (enums.contains(e->hash)) out += enum_text(*e);
    out += "\n";
    for (const Type* t : p.structs)
        if (mirrors.contains(t->hash)) out += mirror_text(*t);
    out += "\n";
    for (const Type* t : p.structs)
        if (converts.contains(t->hash)) out += convert_decl_text(*t);
    return out + "\n}  // namespace jage::python::generated\n";
}

// The command functions, in as many files as keep each within `max_text` with its shared header; the files past the last one hold no code.
std::uint32_t cli_sources(const std::string& banner, std::size_t shared, std::size_t max_text, std::vector<std::pair<std::string, std::string>>& files) {
    const std::string top = banner + "#include \"jage_generated.hpp\"\n\nnamespace jage::python::generated {\n\n";
    const auto between = [](std::uint32_t f) { return "\nvoid register_cli_" + unit_tag(f) + "(nb::module_& cli) {\n"; };
    const std::string foot = "}\n\n}  // namespace jage::python::generated\n";
    const std::size_t frame = shared + top.size() + between(0).size() + foot.size();
    std::uint32_t used = 0;
    std::string fns, calls;
    const auto end_file = [&] {
        files.emplace_back(cli_name(used), top + fns + between(used) + calls + foot);
        ++used;
        fns.clear();
        calls.clear();
    };
    std::size_t index = 0;
    for (const core::Command& c : core::commands()) {
        const std::string doc = std::string(c.summary) + "\n\nCLI: jage " + std::string(c.name) + (c.usage.empty() ? "" : " " + std::string(c.usage));
        const std::string name = "bind_cli_" + std::to_string(index++);
        const std::string fn = "static JAGE_GENERATED_APART void " + name + "(nb::module_& cli) {\n    cli.def(" + cpp_literal(cli_identifier(c.name)) +
                               ", [](nb::args a) { return ::jage::python::run_cli(" + cpp_literal(c.name) + ", a); }, " + cpp_literal(doc) + ");\n}\n";
        const std::string call = "    " + name + "(cli);\n";
        if (!fns.empty() && used + 1 < kBindingCliFiles && frame + fns.size() + calls.size() + fn.size() + call.size() > max_text) end_file();
        fns += fn;
        calls += call;
    }
    if (!fns.empty()) end_file();
    for (std::uint32_t f = used; f < kBindingCliFiles; ++f) files.emplace_back(cli_name(f), banner);
    return used;
}

void binding_sources(const std::vector<GeneratorOutput>& ext, std::uint32_t units, std::size_t max_cli, std::vector<std::pair<std::string, std::string>>& files) {
    const Plan p = plan();
    const std::string banner = "// <auto-generated> by `jage python`; do not edit. </auto-generated>\n";
    // the shared header names no schema type, so it does not grow with the registries
    std::string head = banner +
                       "#pragma once\n#include <array>\n#include <cstdint>\n#include <cstring>\n#include <optional>\n#include <string>\n#include <vector>\n\n"
                       "#include \"runtime.hpp\"\n\nnamespace jage::python::generated {\nnamespace nb = nanobind;\n\n";
    for (std::uint32_t u = 0; u < units; ++u) head += "void register_types_" + unit_tag(u) + "(nb::module_& m, nb::module_& types);\n";
    for (std::uint32_t f = 0; f < kBindingCliFiles; ++f) head += "void register_cli_" + unit_tag(f) + "(nb::module_& cli);\n";
    head += "\n// every binding in a function of its own: one function holding them all costs the optimiser more than linear\n"
            "#if defined(_MSC_VER) && !defined(__clang__)\n#define JAGE_GENERATED_APART __declspec(noinline)\n#else\n"
            "#define JAGE_GENERATED_APART __attribute__((noinline))\n#endif\n";
    head += "\n}  // namespace jage::python::generated\n";
    files.emplace_back("jage_generated.hpp", head);

    // each struct's conversions and class go to one unit: contiguous runs of the plan, balanced by text size
    std::vector<std::string> body(p.structs.size()), classes(p.structs.size());
    std::vector<std::uint64_t> sizes(p.structs.size());
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < p.structs.size(); ++i) {
        emit_load_store(*p.structs[i], body[i]);
        const std::string name(p.structs[i]->name);
        classes[i] = "static JAGE_GENERATED_APART void bind_" + name + "([[maybe_unused]] nb::module_& m, [[maybe_unused]] nb::module_& types) {\n";
        emit_class(*p.structs[i], classes[i]);
        classes[i] += "}\n";
        sizes[i] = body[i].size() + classes[i].size() + mirror_text(*p.structs[i]).size() + convert_decl_text(*p.structs[i]).size();
        total += sizes[i];
    }
    std::vector<std::string> defs(units), regs(units), calls(units);
    std::vector<std::vector<const Type*>> own(units);
    std::uint64_t before = 0;
    for (std::size_t i = 0; i < p.structs.size(); ++i) {
        const std::uint64_t mid = before + sizes[i] / 2;
        const std::uint32_t u = static_cast<std::uint32_t>(std::min<std::uint64_t>(units - 1, total == 0 ? 0 : mid * units / total));
        defs[u] += body[i];
        regs[u] += classes[i];
        calls[u] += "    bind_" + std::string(p.structs[i]->name) + "(m, types);\n";
        own[u].push_back(p.structs[i]);
        before += sizes[i];
    }
    for (std::uint32_t u = 0; u < units; ++u) {
        const std::string unused = "[[maybe_unused]] ";
        files.emplace_back(unit_header_name(u), unit_header(p, own[u], banner));
        files.emplace_back(unit_name(u), banner + "#include \"" + unit_header_name(u) + "\"\n\nnamespace jage::python::generated {\n\n" + defs[u] + "\n" + regs[u] +
                                             "\nvoid register_types_" + unit_tag(u) + "(" + unused + "nb::module_& m, " + unused + "nb::module_& types) {\n" + calls[u] +
                                             "}\n\n}  // namespace jage::python::generated\n");
    }

    std::string out = banner + "#include \"jage_generated.hpp\"\n";
    std::set<std::string> includes;
    for (const GeneratorOutput& o : ext) {
        std::size_t at = 0;
        while (at < o.includes.size()) {
            const std::size_t nl = o.includes.find('\n', at);
            const std::string line = o.includes.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
            if (!line.empty()) includes.insert(line);
            if (nl == std::string::npos) break;
            at = nl + 1;
        }
    }
    for (const std::string& i : includes) out += i + "\n";
    std::string fns, body_all;
    for (const Type* e : p.enums) {
        fns += "static JAGE_GENERATED_APART void bind_enum_" + std::string(e->name) + "([[maybe_unused]] nb::module_& m, nb::module_& types) {\n";
        fns += "    nb::enum_<E_" + std::string(e->name) + "> e(types, " + cpp_literal(e->name) + ", nb::is_arithmetic(), " +
               cpp_literal("Schema enum " + std::string(e->name) + ".") + ");\n";
        for (std::size_t i = 0; i < e->enum_entries.size(); ++i)
            fns += "    e.value(" + cpp_literal(python_identifier(e->enum_entries[i].name)) + ", E_" + std::string(e->name) + "::v" + std::to_string(i) + ");\n";
        if (!e->module.empty())
            fns += "    ::jage::python::module_namespace(m, " + cpp_literal(module_identifier(e->module)) + ").attr(" + cpp_literal(e->name) + ") = e;\n";
        fns += "}\n";
        body_all += "    bind_enum_" + std::string(e->name) + "(m, types);\n";
    }
    for (std::uint32_t u = 0; u < units; ++u) body_all += "    register_types_" + unit_tag(u) + "(m, types);\n";
    const std::uint32_t cli_files = cli_sources(banner, head.size(), max_cli, files);
    for (std::uint32_t f = 0; f < cli_files; ++f) body_all += "    register_cli_" + unit_tag(f) + "(cli);\n";
    std::string enums;
    for (const Type* e : p.enums) enums += enum_text(*e);
    out += "\nnamespace jage::python::generated {\n\n" + enums + "\n" + fns + "\nvoid register_all(nb::module_& m) {\n"
           "    nb::module_ types = m.def_submodule(\"types\", \"The schema types of this build (generated, manual chapter 20).\");\n"
           "    nb::module_ cli = m.def_submodule(\"cli\", \"Every `jage` CLI command as a function (generated, manual chapter 20).\");\n"
           "    (void)m.def_submodule(\"modules\", \"The schema types of each module of the build (generated, manual chapter 20).\");\n" + body_all;
    for (const GeneratorOutput& o : ext) out += o.bindings;
    out += "}\n\n}  // namespace jage::python::generated\n";
    files.emplace_back("jage_generated.cpp", out);
}


std::string stub_types() {
    const Plan p = plan();
    std::string out =
        "# <auto-generated> by `jage python` from the schema registry; do not edit. </auto-generated>\n"
        "from __future__ import annotations\n\nimport enum\nfrom typing import Any, ClassVar, Self\n\nimport numpy\n\n"
        "from . import Color, Quat, Quatd, Vec2, Vec3, Vec3d, Vec4\n\n";
    for (const Type* e : p.enums) {
        out += "class " + std::string(e->name) + "(enum.IntEnum):\n";
        for (const auto& entry : e->enum_entries) out += "    " + python_identifier(entry.name) + " = " + std::to_string(entry.value) + "\n";
        out += "\n";
    }
    for (const Type* t : p.structs) {
        out += "class " + std::string(t->name) + ":\n";
        out += "    schema_name: ClassVar[str]\n    schema_hash: ClassVar[int]\n    schema_version: ClassVar[int]\n    schema_module: ClassVar[str]\n"
               "    is_component: ClassVar[bool]\n    internal: ClassVar[bool]\n    dtype: ClassVar[numpy.dtype[Any]]\n";
        std::string args;
        for (const Field& f : t->fields) {
            if (!bindable(f)) continue;
            args += ", " + python_identifier(f.name) + ": " + py_field(f) + " | None = None";
        }
        out += "    def __init__(self" + (args.empty() ? std::string() : ", *" + args) + ") -> None: ...\n";
        for (const Field& f : t->fields) {
            if (!bindable(f)) continue;
            out += "    " + python_identifier(f.name) + ": " + py_field(f) + "\n";
        }
        out += "    def to_dict(self) -> dict[str, Any]: ...\n    @classmethod\n    def from_dict(cls, data: dict[str, Any]) -> Self: ...\n"
               "    def __copy__(self) -> Self: ...\n    def __eq__(self, other: object) -> bool: ...\n\n";
    }
    return out;
}

std::string stub_cli() {
    std::string out = "# <auto-generated> by `jage python` from the command registry; do not edit. </auto-generated>\n"
                      "from __future__ import annotations\n\nfrom . import CliResult\n\n"
                      "def run(command: str, *args: str) -> CliResult:\n    \"Runs `jage <command> args...` in the process.\"\n\n";
    for (const core::Command& c : core::commands())
        out += "def " + cli_identifier(c.name) + "(*args: str) -> CliResult:\n    " + python_literal(std::string(c.summary) + " (CLI: jage " + std::string(c.name) +
               (c.usage.empty() ? "" : " " + std::string(c.usage)) + ")") + "\n\n";
    return out;
}

std::string stub_modules(std::string_view module) {
    std::string out = "# <auto-generated> by `jage python` from the schema registry; do not edit. </auto-generated>\n";
    if (module.empty()) {
        std::set<std::string> names;
        for (const Type* t : schema::types())
            if (!t->module.empty()) names.insert(module_identifier(t->module));
        out += "from __future__ import annotations\n\n";
        for (const std::string& n : names) out += "from . import " + n + " as " + n + "\n";
        return out;
    }
    out += "from __future__ import annotations\n\n";
    for (const Type* t : schema::types())
        if (module_identifier(t->module) == module && (!is_enum(*t) || !t->enum_entries.empty()))
            out += "from ..types import " + std::string(t->name) + " as " + std::string(t->name) + "\n";
    return out;
}

std::vector<GeneratorOutput> run_extensions() {
    std::vector<GeneratorOutput> r;
    for (const GeneratorExtension& e : generator_extensions()) {
        GeneratorOutput o;
        e.generate(o);
        r.push_back(std::move(o));
    }
    return r;
}


std::string_view option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == name) return args[i + 1];
    return fallback;
}

int cmd_python(std::span<const std::string_view> args) {
    const std::string dir(option(args, "--out", "."));
    const std::string_view units_text = option(args, "--units", "1");
    std::uint32_t units = 0;
    const auto [end, ec] = std::from_chars(units_text.data(), units_text.data() + units_text.size(), units);
    if (ec != std::errc{} || end != units_text.data() + units_text.size() || units < 1 || units > kMaxBindingUnits) {
        core::emit(core::Severity::Error, "python", "python: --units takes a count from 1 to 64");
        return 1;
    }
    const auto files = generate_files(units);
    if (const std::string error = binding_size_error(files, units); !error.empty()) {
        core::emit(core::Severity::Error, "python", error);
        return 1;
    }
    // units of a build with a larger count are in no target; only this generator's exact names are removed
    for (std::uint32_t u = units; u < kMaxBindingUnits; ++u)
        for (const std::string& name : {unit_name(u), unit_header_name(u)}) {
            const std::string stale = platform::join(dir, name);
            if (platform::exists(stale) && !platform::remove_file(stale)) {
                core::emit(core::Severity::Error, "python", "python: cannot remove " + name + " of a build with more units");
                return 1;
            }
        }
    for (const auto& [rel, text] : files) {
        const std::string path = platform::join(dir, rel);
        const std::size_t slash = rel.find_last_of('/');
        if (slash != std::string::npos && !platform::create_directories(platform::join(dir, rel.substr(0, slash)))) {
            core::emit(core::Severity::Error, "python", "python: cannot create an output directory");
            return 1;
        }
        // Unchanged files keep their mtime so the module does not rebuild.
        std::string have;
        if (platform::read_text(path, have) && have == text) continue;
        if (!platform::write_text(path, text)) {
            core::emit(core::Severity::Error, "python", "python: cannot write an output file");
            return 1;
        }
    }
    return 0;
}

void docs_reference(std::string& out) { generate_reference(out); }

void docs_stubs(std::string& out) {
    out += "# <auto-generated> by `jage docs`; do not edit. </auto-generated>\n";
    for (const auto& [rel, text] : generate_files()) {
        if (!rel.ends_with(".pyi")) continue;
        out += "\n# ==== " + rel + "\n" + text;
    }
}

}  // namespace

GeneratorExtensionRegistration::GeneratorExtensionRegistration(const GeneratorExtension& e) noexcept {
    auto& r = extension_registry();
    r.push_back(e);
    std::sort(r.begin(), r.end(), [](const GeneratorExtension& a, const GeneratorExtension& b) { return a.name < b.name; });
}

std::span<const GeneratorExtension> generator_extensions() noexcept { return extension_registry(); }

std::string python_identifier(std::string_view name) {
    std::string r;
    for (const char c : name) r += (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ? c : '_';
    if (r.empty() || (r[0] >= '0' && r[0] <= '9')) r.insert(r.begin(), '_');
    for (const std::string_view k : kKeywords)
        if (r == k) { r += '_'; break; }
    return r;
}

std::string cli_identifier(std::string_view command) {
    std::string r = python_identifier(command);
    if (r == "run" || r == "CliResult" || r == "annotations") r += '_';
    return r;
}

std::string cpp_literal(std::string_view text) {
    std::string r = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': r += "\\\""; break;
            case '\\': r += "\\\\"; break;
            case '\n': r += "\\n"; break;
            case '\t': r += "\\t"; break;
            case '\r': r += "\\r"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\%03o", static_cast<unsigned>(static_cast<unsigned char>(c))); r += b; }
                else r += c;
        }
    }
    return r + "\"";
}

std::string python_literal(std::string_view text) {
    std::string r = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': r += "\\\""; break;
            case '\\': r += "\\\\"; break;
            case '\n': r += "\\n"; break;
            case '\t': r += "\\t"; break;
            case '\r': r += "\\r"; break;
            default: r += c;
        }
    }
    return r + "\"";
}

std::uint64_t layout_hash(const schema::Type& t) noexcept {
    std::uint64_t h = core::fnv1a64(t.name);
    auto mix = [&h](std::uint64_t v) { h = core::hash_combine(h, v); };
    mix(t.version);
    mix(t.size);
    mix(t.align);
    mix(t.is_component ? 1 : 0);
    for (const Field& f : t.fields) {
        mix(core::fnv1a64(f.name));
        mix(static_cast<std::uint64_t>(f.kind));
        mix(f.offset);
        mix(f.size);
        mix(f.count);
        mix(f.type);
        mix(static_cast<std::uint64_t>(f.element));
        mix(f.element_size);
    }
    for (const auto& e : t.enum_entries) {
        mix(core::fnv1a64(e.name));
        mix(static_cast<std::uint64_t>(e.value));
    }
    return h;
}

std::vector<std::pair<std::string, std::string>> generate_files(std::uint32_t units, std::size_t max_cli) {
    const std::vector<GeneratorOutput> ext = run_extensions();
    std::vector<std::pair<std::string, std::string>> files;
    binding_sources(ext, std::clamp<std::uint32_t>(units, 1, kMaxBindingUnits), max_cli, files);
    std::string init = "# <auto-generated> by `jage python`; do not edit. </auto-generated>\n";
    init += kRuntimeStubs;
    init += "\nfrom . import cli as cli\nfrom . import modules as modules\nfrom . import types as types\n";
    for (const GeneratorOutput& o : ext)
        for (const auto& [sub, text] : o.stubs)
            if (sub != "__init__" && sub.find('/') == std::string::npos) init += "from . import " + sub + " as " + sub + "\n";
    std::string exports = "# Generated by jage python.\n";
    for (const GeneratorOutput& o : ext)
        for (const std::string& name : o.package_exports)
            exports += "from ._jage import " + name + " as " + name + "\n";
    files.emplace_back("_exports.py", exports);
    files.emplace_back("_jage/__init__.pyi", init);
    files.emplace_back("_jage/cli.pyi", stub_cli());
    files.emplace_back("_jage/types.pyi", stub_types());
    files.emplace_back("_jage/modules/__init__.pyi", stub_modules({}));
    std::set<std::string> modules;
    for (const Type* t : schema::types())
        if (!t->module.empty()) modules.insert(module_identifier(t->module));
    for (const std::string& m : modules) files.emplace_back("_jage/modules/" + m + ".pyi", stub_modules(m));
    for (const GeneratorOutput& o : ext)
        for (const auto& [sub, text] : o.stubs) {
            const std::string path = "_jage/" + sub + ".pyi";
            auto it = std::find_if(files.begin(), files.end(), [&](const auto& f) { return f.first == path; });
            if (it != files.end()) it->second += "\n" + text;
            else files.emplace_back(path, text);
        }
    std::sort(files.begin(), files.end());
    return files;
}

std::string binding_size_error(const std::vector<std::pair<std::string, std::string>>& files, std::uint32_t units, std::size_t max_unit, std::size_t max_main) {
    const auto size_of = [&files](std::string_view name) -> std::size_t {
        for (const auto& [n, t] : files)
            if (n == name) return t.size();
        return 0;
    };
    const std::size_t shared = size_of("jage_generated.hpp");
    for (const auto& [n, t] : files) {
        const bool cli = n.starts_with("jage_generated_cli_"), main = n == "jage_generated.cpp";
        if (!main && !cli && !(n.starts_with("jage_generated_types_") && n.ends_with(".cpp"))) continue;
        const std::size_t headers = shared + (main || cli ? 0 : size_of(n.substr(0, n.size() - 4) + ".hpp"));
        const std::size_t size = headers + t.size(), bound = main || cli ? max_main : max_unit;
        if (size <= bound) continue;
        return "python: " + n + " holds " + std::to_string(size) + " bytes of text with its headers (" + std::to_string(headers) + " of them the headers'), above the bound of " +
               std::to_string(bound) + " for one compile; " +
               (main  ? "--units does not shrink this file: its enums and extension bindings need a unit of their own"
                : cli ? "raise kBindingCliFiles (now " + std::to_string(kBindingCliFiles) + ") and `_cli_files` in engine/python/module/CMakeLists.txt"
                      : "raise --units (now " + std::to_string(units) + ", `_binding_units` in engine/python/module/CMakeLists.txt)");
    }
    return {};
}

void generate_reference(std::string& out) {
    const Plan p = plan();
    out += "# Python reference\n\nGenerated by `jage docs` from the schema registry, the command registry and the Python generator's extensions; "
           "do not edit. `tools/gates/docs_current.py` fails CI when this file is stale. The runtime (worlds, simulations, views, "
           "snapshots, random streams) is described in manual chapter 20; the stubs are `jage.pyi` next to this file.\n\n";
    out += "## Types\n\nOne class per schema type in `jage.types` (a module's types also in `jage.modules.<module>`): keyword constructor with the "
           "registry's defaults, one attribute per field, `to_dict`, `from_dict`, `dtype` (the NumPy structured dtype of a column, the "
           "layout of `World.view`). Engine fixtures (internal types) are bound but not listed.\n\n";
    for (const Type* t : p.structs) {
        if (t->internal) continue;
        out += "### `" + std::string(t->name) + "`\n\n" + (t->is_component ? "Component" : t->is_event ? "Event" : "Struct") + ", version " + std::to_string(t->version) + ", " +
               std::to_string(t->size) + " bytes, hash `" + hex64(t->hash) + "`" + (t->module.empty() ? "" : ", module `" + std::string(t->module) + "`") + ".\n\n";
        if (t->fields.empty()) { out += "No fields (a tag).\n\n"; continue; }
        out += "| Field | Python | NumPy | Offset | Notes |\n|---|---|---|---|---|\n";
        for (const Field& f : t->fields) {
            std::string notes(f.doc);
            if (!bindable(f)) notes += std::string(notes.empty() ? "" : "; ") + "not bound";
            if (f.has_min || f.has_max) {
                char b[96];
                if (f.has_min && f.has_max) std::snprintf(b, sizeof b, "range %g to %g", f.min, f.max);
                else if (f.has_min) std::snprintf(b, sizeof b, "min %g", f.min);
                else std::snprintf(b, sizeof b, "max %g", f.max);
                notes += std::string(notes.empty() ? "" : "; ") + b;
            }
            if (f.ecef) notes += std::string(notes.empty() ? "" : "; ") + "ECEF metres";
            out += "| `" + python_identifier(f.name) + "` | `" + py_field(f) + "` | " + escape_md(numpy_field(f)) + " | " + std::to_string(f.offset) + " | " + escape_md(notes) + " |\n";
        }
        out += "\n";
    }
    out += "## Enums\n\n`enum.IntEnum` classes in `jage.types`.\n\n| Enum | Members |\n|---|---|\n";
    for (const Type* e : p.enums) {
        if (e->internal) continue;
        std::string members;
        for (const auto& entry : e->enum_entries) members += (members.empty() ? "" : ", ") + python_identifier(entry.name) + " = " + std::to_string(entry.value);
        out += "| `" + std::string(e->name) + "` | " + members + " |\n";
    }
    out += "\n## CLI commands\n\n`jage.cli.<name>(*args)` runs `jage <command> args...` in the process and returns a `CliResult` (exit code and "
           "captured output); `jage.cli.run(command, *args)` takes the name as text.\n\n| Function | Command | Summary |\n|---|---|---|\n";
    for (const core::Command& c : core::commands())
        out += "| `" + cli_identifier(c.name) + "` | `jage " + std::string(c.name) + "` | " + escape_md(c.summary) + " |\n";
    out += "\n";
    for (const GeneratorOutput& o : run_extensions()) out += o.reference;
}

}  // namespace jage::python

JAGE_COMMAND("python", "python", "write the Python binding sources and type stubs of this build (the module's build runs it)", "--out <dir> [--units <n>]",
             &jage::python::cmd_python, None,
             {.values = "units", .paths = "out"});
JAGE_DOCS_SECTION("python.md", &jage::python::docs_reference);
// test-scene probe: the generated source names every schema type and every command of the build
static bool probe_python_generator() {
    const auto files = jage::python::generate_files(4);
    std::string src;
    for (const auto& [name, text] : files)
        if (name.starts_with("jage_generated")) src += text;
    for (const jage::schema::Type* t : jage::schema::types()) {
        const bool is_enum = t->defaults == nullptr && t->fields.empty() && !t->is_component;
        if (is_enum && t->enum_entries.empty()) continue;
        if (src.find((is_enum ? "E_" : "M_") + std::string(t->name)) == std::string::npos) return false;
    }
    for (const jage::core::Command& c : jage::core::commands())
        if (src.find("run_cli(" + jage::python::cpp_literal(c.name)) == std::string::npos) return false;
    return !src.empty();
}
JAGE_TEST_SCENE_PROBE("generator-covers-registry", "python", &probe_python_generator);
JAGE_DOCS_SECTION("jage.pyi", &jage::python::docs_stubs);
