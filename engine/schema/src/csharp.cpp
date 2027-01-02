// The C# component surface: every schema type as a struct with the exact C++ layout (manual chapter 22).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>

#include "jage/core/docs.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/schema/schema.hpp"

namespace jage::schema {
namespace {

const std::set<std::string_view>& keywords() {
    static const std::set<std::string_view> k{"abstract", "as", "base", "bool", "break", "byte", "case", "catch", "char", "checked", "class", "const",
        "continue", "decimal", "default", "delegate", "do", "double", "else", "enum", "event", "explicit", "extern", "false", "finally", "fixed", "float",
        "for", "foreach", "goto", "if", "implicit", "in", "int", "interface", "internal", "is", "lock", "long", "namespace", "new", "null", "object",
        "operator", "out", "override", "params", "private", "protected", "public", "readonly", "ref", "return", "sbyte", "sealed", "short", "sizeof",
        "stackalloc", "static", "string", "struct", "switch", "this", "throw", "true", "try", "typeof", "uint", "ulong", "unchecked", "unsafe", "ushort",
        "using", "virtual", "void", "volatile", "while"};
    return k;
}

// a C# double literal that reads back as the same double
std::string literal(double v) { return core::json::shortest_number(v); }
std::string ident(std::string_view name) { return keywords().contains(name) ? "@" + std::string(name) : std::string(name); }

// "geo-origin" -> "GeoOrigin": a declaration name as a C# member name.
std::string pascal(std::string_view name) {
    std::string out;
    bool up = true;
    for (const char c : name) {
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alnum) { up = true; continue; }
        out += up && c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        up = false;
    }
    if (out.empty() || (out.front() >= '0' && out.front() <= '9')) out.insert(out.begin(), '_');
    return out;
}

std::string route_name(EventRoute r) {
    switch (r) {
        case EventRoute::Local: return "Local";
        case EventRoute::ServerToClients: return "ServerToClients";
        case EventRoute::ServerToOwner: return "ServerToOwner";
        case EventRoute::ClientToServer: return "ClientToServer";
    }
    return "Local";
}

std::string group_cs(SystemGroup g) {
    switch (g) {
        case SystemGroup::Simulation: return "Simulation";
        case SystemGroup::LateSimulation: return "LateSimulation";
        case SystemGroup::Presentation: return "Presentation";
        case SystemGroup::Input: return "Input";
        case SystemGroup::Predicted: return "Predicted";
    }
    return "Simulation";
}

std::string summary(std::string_view indent, std::string_view text) { return std::string(indent) + "/// <summary>" + core::xml_text(text) + "</summary>\n"; }

std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%016llxUL", static_cast<unsigned long long>(v));
    return b;
}

std::string hash_array(const std::vector<std::uint64_t>& hashes) {
    if (hashes.empty()) return "global::System.Array.Empty<ulong>()";
    std::string out = "new ulong[] { ";
    for (std::size_t i = 0; i < hashes.size(); ++i) out += (i != 0 ? ", " : "") + hex(hashes[i]);
    return out + " }";
}

std::string cs_type(const Field& f, Kind kind, std::uint64_t type) {
    switch (kind) {
        case Kind::Bool: return "bool";
        case Kind::I8: return "sbyte";
        case Kind::I16: return "short";
        case Kind::I32: return "int";
        case Kind::I64: return "long";
        case Kind::U8: return "byte";
        case Kind::U16: return "ushort";
        case Kind::U32: return "uint";
        case Kind::U64: return "ulong";
        case Kind::F32: return "float";
        case Kind::F64: return "double";
        case Kind::Vec2: return "Jage.Vec2";
        case Kind::Vec3: return "Jage.Vec3";
        case Kind::Vec4: return "Jage.Vec4";
        case Kind::Quat: return "Jage.Quat";
        case Kind::Color: return "Jage.Color";
        case Kind::StringId: return "Jage.StringId";
        case Kind::EntityRef: return "Jage.EntityRef";
        case Kind::AssetRef: return "Jage.AssetRef";
        case Kind::LocalizedString: return "Jage.LocalizedString";
        case Kind::LocalizedAsset: return "Jage.LocalizedAsset";
        case Kind::Enum: case Kind::Struct: {
            const Type* t = find_type(type);
            if (t != nullptr && t->name == "ContentHash") return "Jage.ContentHash";
            return t != nullptr ? std::string(t->name) : "byte";
        }
        case Kind::Buffer: return "Jage.DynamicBuffer<" + cs_type(f, f.element, f.type) + ">";
        case Kind::Vec3d: return "Jage.Vec3d";
        case Kind::Quatd: return "Jage.Quatd";
    }
    return "byte";
}

// an enum's C# underlying type: the size of the fields that hold it, signed when an entry is negative
std::string underlying(const Type& e, const std::unordered_map<std::uint64_t, std::uint32_t>& sizes) {
    bool negative = false;
    for (const EnumEntry& x : e.enum_entries) negative = negative || x.value < 0;
    const auto it = sizes.find(e.hash);
    switch (it != sizes.end() ? it->second : 4u) {
        case 1: return negative ? "sbyte" : "byte";
        case 2: return negative ? "short" : "ushort";
        case 8: return negative ? "long" : "ulong";
        default: return negative ? "int" : "uint";
    }
}

template <class T>
T load(const char* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

template <class T>
std::string cs_number(const char* p) {
    const T v = load<T>(p);
    if constexpr (std::is_floating_point_v<T>) {
        const std::string type = sizeof(T) == 4 ? "float" : "double";
        if (std::isnan(v)) return type + ".NaN";
        if (std::isinf(v)) return type + (v < 0 ? ".NegativeInfinity" : ".PositiveInfinity");
        return core::json::shortest_number(v) + (sizeof(T) == 4 ? "f" : "d");
    } else {
        return std::to_string(v);
    }
}

bool any_set(const char* p, std::size_t n) {
    return std::any_of(p, p + n, [](char c) { return c != 0; });
}

// "new() { x = 1f }": the members that are not 0, one letter each
template <class T>
std::string cs_vector(const char* p, std::string_view members) {
    std::string out;
    for (std::size_t i = 0; i < members.size(); ++i)
        if (any_set(p + i * sizeof(T), sizeof(T))) out += (out.empty() ? "new() { " : ", ") + std::string(1, members[i]) + " = " + cs_number<T>(p + i * sizeof(T));
    return out + " }";
}

std::string cs_enum(std::uint64_t type, const char* p, std::uint32_t size) {
    const Type* e = find_type(type);
    if (e == nullptr) return "0";
    std::uint64_t bits = 0;
    for (std::uint32_t i = 0; i < size && i < 8; ++i) bits |= static_cast<std::uint64_t>(static_cast<unsigned char>(p[i])) << (8 * i);
    const std::uint64_t mask = size >= 8 ? ~std::uint64_t{0} : (std::uint64_t{1} << (8 * size)) - 1;
    for (const EnumEntry& x : e->enum_entries)
        if ((static_cast<std::uint64_t>(x.value) & mask) == bits) return std::string(e->name) + "." + ident(x.name);
    return bits == 0 ? "0" : "unchecked((" + std::string(e->name) + ")" + std::to_string(bits) + ")";
}

// a value that is no struct and no buffer, as a C# expression
std::string cs_value(const Field& f, const char* p) {
    switch (f.kind) {
        case Kind::Bool: return *p != 0 ? "true" : "false";
        case Kind::I8: return cs_number<std::int8_t>(p);
        case Kind::I16: return cs_number<std::int16_t>(p);
        case Kind::I32: return cs_number<std::int32_t>(p);
        case Kind::I64: return cs_number<std::int64_t>(p);
        case Kind::U8: return cs_number<std::uint8_t>(p);
        case Kind::U16: return cs_number<std::uint16_t>(p);
        case Kind::U32: return cs_number<std::uint32_t>(p);
        case Kind::U64: return cs_number<std::uint64_t>(p);
        case Kind::F32: return cs_number<float>(p);
        case Kind::F64: return cs_number<double>(p);
        case Kind::Vec2: return cs_vector<float>(p, "xy");
        case Kind::Vec3: return cs_vector<float>(p, "xyz");
        case Kind::Vec4: case Kind::Quat: return cs_vector<float>(p, "xyzw");
        case Kind::Color: return cs_vector<float>(p, "rgba");
        case Kind::Vec3d: return cs_vector<double>(p, "xyz");
        case Kind::Quatd: return cs_vector<double>(p, "xyzw");
        case Kind::StringId: return "new() { hash = " + hex(load<std::uint64_t>(p)) + " }";
        case Kind::EntityRef: case Kind::AssetRef: return "new() { id = " + hex(load<std::uint64_t>(p)) + " }";
        case Kind::LocalizedString: case Kind::LocalizedAsset: return "new() { term = " + hex(load<std::uint64_t>(p)) + " }";
        case Kind::Enum: return cs_enum(f.type, p, f.size);
        case Kind::Struct: case Kind::Buffer: break;
    }
    return "default";
}

std::string cs_zero(const Field& f) {
    static constexpr char kZero[8]{};
    switch (f.kind) {
        case Kind::Bool: return "false";
        case Kind::Enum: return cs_enum(f.type, kZero, std::min(f.size, 8u));
        case Kind::Vec2: case Kind::Vec3: case Kind::Vec4: case Kind::Quat: case Kind::Color: case Kind::Vec3d: case Kind::Quatd:
        case Kind::StringId: case Kind::EntityRef: case Kind::AssetRef: case Kind::LocalizedString: case Kind::LocalizedAsset: return "default";
        default: return "0";
    }
}

// What a new value has that a zeroed one lacks: the constructor's statements, and per member its path, its zero and its registered value.
struct Defaults {
    std::string statements;
    std::string changes;
};

void collect_defaults(Defaults& out, const Type& t, const void* data, const std::string& path) {
    for (const Field& f : t.fields)
        for (std::uint32_t k = 0; k < std::max(f.count, 1u); ++k) {
            const char* p = static_cast<const char*>(data) + f.offset + static_cast<std::size_t>(k) * f.size;
            const std::string at = path + (f.count > 1 ? std::string(f.name) + std::to_string(k) : ident(f.name));
            if (f.kind == Kind::Struct) {
                if (const Type* nested = find_type(f.type)) collect_defaults(out, *nested, p, at + ".");
            } else if (f.kind == Kind::Buffer) {
                // the header's capacity: how many elements fit inline
                if (f.inline_capacity != 0)
                    out.statements += "            global::System.Runtime.CompilerServices.Unsafe.Add(ref global::System.Runtime.CompilerServices.Unsafe.As<" + cs_type(f, f.kind, f.type) + ", uint>(ref " + at + "), 3) = " +
                                      std::to_string(f.inline_capacity) + ";\n";
            } else if (any_set(p, f.size)) {
                const std::string value = cs_value(f, p);
                std::string name = at;
                std::erase(name, '@');
                out.statements += "            " + at + " = " + value + ";\n";
                out.changes += (out.changes.empty() ? "\"" : ", \"") + name + "\", \"" + cs_zero(f) + "\", \"" + value + "\"";
            }
        }
}

Defaults defaults_of(const Type& t) {
    Defaults out;
    if (t.defaults != nullptr) collect_defaults(out, t, t.defaults, {});
    return out;
}

// The analyser's rows. The two ambient types gave their defaults through constructors of their own before, so nothing changed for them.
std::string emit_cs_changes(const Type& t, const Defaults& d) {
    if (d.changes.empty() || t.name == "AmbientVolume" || t.name == "RendererAmbient") return {};
    return "    [Jage.NewDefaults(" + d.changes + ")]\n";
}

// `new T()` starts from the registered defaults, a member that JSON leaves out stays 0 (manual 22, "New values").
void emit_cs_constructors(std::string& out, const Type& t, const Defaults& d) {
    if (d.statements.empty()) return;
    const std::string name(t.name);
    const std::string hide = "global::System.ComponentModel.EditorBrowsable(global::System.ComponentModel.EditorBrowsableState.Never)]";
    out += summary("        ", "Every field at its registered default; default(" + name + ") and the elements of a new array are all 0.");
    out += "        public " + name + "()\n        {\n            this = default;\n" + d.statements + "        }\n";
    out += summary("        ", "The constructor System.Text.Json takes: a member the text leaves out is 0.");
    out += "        [global::System.Text.Json.Serialization.JsonConstructor, " + hide + "\n";
    out += "        public " + name + "(Jage.FromJson fromJson = default) { this = default; }\n";
    out += summary("        ", "The property System.Text.Json matches that constructor's argument with; no text holds it.");
    out += "        [global::System.Text.Json.Serialization.JsonIgnore, global::System.Runtime.Serialization.IgnoreDataMember, " + hide + "\n";
    out += "        public readonly Jage.FromJson FromJson => default;\n";
}


std::string telemetry_category_cs(TelemetryCategory c) {
    return c == TelemetryCategory::Crash ? "Crash" : "Usage";
}

void emit_cs_json_value(std::string& out, const Field& f, Kind kind, std::uint64_t type_hash, const std::string& expr, std::string_view indent, int depth = 0) {
    const std::string ind(indent);
    switch (kind) {
        case Kind::Bool: out += ind + "w.WriteBooleanValue(" + expr + ");\n"; return;
        case Kind::I8: case Kind::I16: case Kind::I32: case Kind::I64:
            out += ind + "w.WriteNumberValue((long)" + expr + ");\n"; return;
        case Kind::U8: case Kind::U16: case Kind::U32: case Kind::U64:
            out += ind + "w.WriteNumberValue((ulong)" + expr + ");\n"; return;
        case Kind::F32:
            out += ind + "if (!float.IsFinite(" + expr + ")) return \"\";\n";
            out += ind + "w.WriteNumberValue(" + expr + ");\n"; return;
        case Kind::F64:
            out += ind + "if (!double.IsFinite(" + expr + ")) return \"\";\n";
            out += ind + "w.WriteNumberValue(" + expr + ");\n"; return;
        case Kind::Vec2:
            out += ind + "if (!global::Jage.Telemetry.WriteVec2(w, " + expr + ")) return \"\";\n"; return;
        case Kind::Vec3:
            out += ind + "if (!global::Jage.Telemetry.WriteVec3(w, " + expr + ")) return \"\";\n"; return;
        case Kind::Vec4:
            out += ind + "if (!global::Jage.Telemetry.WriteVec4(w, " + expr + ")) return \"\";\n"; return;
        case Kind::Quat:
            out += ind + "if (!global::Jage.Telemetry.WriteQuat(w, " + expr + ")) return \"\";\n"; return;
        case Kind::Color:
            out += ind + "if (!global::Jage.Telemetry.WriteColor(w, " + expr + ")) return \"\";\n"; return;
        case Kind::Vec3d:
            out += ind + "if (!global::Jage.Telemetry.WriteVec3d(w, " + expr + ")) return \"\";\n"; return;
        case Kind::Quatd:
            out += ind + "if (!global::Jage.Telemetry.WriteQuatd(w, " + expr + ")) return \"\";\n"; return;
        case Kind::StringId:
            out += ind + "w.WriteStringValue(global::Jage.EngineMemory.Text(" + expr + ") ?? \"\");\n"; return;
        case Kind::LocalizedString:
            out += ind + "w.WriteStringValue(global::Jage.EngineMemory.Text(" + expr + ") ?? \"\");\n"; return;
        case Kind::LocalizedAsset:
            out += ind + "w.WriteStringValue(global::Jage.EngineMemory.Text(" + expr + ") ?? \"\");\n"; return;
        case Kind::EntityRef:
            out += ind + "w.WriteStringValue(" + expr + ".id.ToString(global::System.Globalization.CultureInfo.InvariantCulture));\n"; return;
        case Kind::AssetRef:
            out += ind + "w.WriteStringValue(" + expr + ".id.ToString(global::System.Globalization.CultureInfo.InvariantCulture));\n"; return;
        case Kind::Enum: {
            const Type* et = find_type(type_hash);
            if (et != nullptr && !et->enum_entries.empty()) {
                out += ind + "switch ((long)" + expr + ")\n" + ind + "{\n";
                std::set<std::int64_t> seen;
                for (const EnumEntry& en : et->enum_entries) {
                    if (!seen.insert(en.value).second) continue;
                    out += ind + "    case " + std::to_string(en.value) + "L: w.WriteStringValue(\"" + std::string(en.name) + "\"); break;\n";
                }
                out += ind + "    default: w.WriteNumberValue((long)" + expr + "); break;\n" + ind + "}\n";
            } else {
                out += ind + "w.WriteNumberValue((long)" + expr + ");\n";
            }
            return;
        }
        case Kind::Struct: {
            const Type* st = find_type(type_hash);
            if (st == nullptr) { out += ind + "w.WriteNullValue();\n"; return; }
            if (fixed_text(*st)) {
                out += ind + "w.WriteStringValue(" + expr + ".ToString());\n";
                return;
            }
            out += ind + "w.WriteStartObject();\n";
            out += ind + "w.WriteNumber(\"$v\", " + std::to_string(st->version) + "u);\n";
            for (const Field& sf : st->fields) {
                out += ind + "w.WritePropertyName(\"" + std::string(sf.name) + "\");\n";
                if (sf.count > 1) {
                    out += ind + "w.WriteStartArray();\n";
                    for (std::uint32_t k = 0; k < sf.count; ++k)
                        emit_cs_json_value(out, sf, sf.kind, sf.type, expr + "." + std::string(sf.name) + std::to_string(k), indent, depth + 1);
                    out += ind + "w.WriteEndArray();\n";
                } else {
                    emit_cs_json_value(out, sf, sf.kind, sf.type, expr + "." + ident(sf.name), indent, depth + 1);
                }
            }
            out += ind + "w.WriteEndObject();\n";
            return;
        }
        case Kind::Buffer: {
            const std::string span = "_b" + std::to_string(depth);
            const std::string idx = "_i" + std::to_string(depth);
            out += ind + "{\n";
            out += ind + "    w.WriteStartArray();\n";
            out += ind + "    var " + span + " = " + expr + ".AsReadOnlySpan();\n";
            out += ind + "    for (int " + idx + " = 0; " + idx + " < " + span + ".Length; ++" + idx + ")\n" + ind + "    {\n";
            emit_cs_json_value(out, f, f.element, f.type, span + "[" + idx + "]", ind + "        ", depth + 1);
            out += ind + "    }\n";
            out += ind + "    w.WriteEndArray();\n";
            out += ind + "}\n";
            return;
        }
    }
}

void emit_cs_telemetry_struct(std::string& out, const Type& t, std::string_view module = {}) {
    std::string head = t.doc.empty() ? "The " + std::string(t.name) + " telemetry event" : std::string(t.doc);
    if (!head.ends_with('.')) head += '.';
    out += summary("    ", head + " Schema version " + std::to_string(t.version) + ", category " +
                           std::string(telemetry_category_name(t.telemetry_category)) + ", " +
                           std::to_string(t.size) + " bytes (the engine's docs/api/events.md lists its fields).");
    out += "    [StructLayout(LayoutKind.Explicit, Size = " + std::to_string(t.size) + ")]\n";
    out += "    [Jage.Schema(\"" + std::string(t.name) + "\", Version = " + std::to_string(t.version) +
           ", Hash = " + hex(t.hash) + ", Telemetry = true, Category = Jage.TelemetryCategory." +
           telemetry_category_cs(t.telemetry_category) + ")]\n";
    const Defaults defaults = defaults_of(t);
    out += emit_cs_changes(t, defaults);
    out += "    public partial struct " + std::string(t.name) + " : Jage.ITelemetryEvent\n    {\n";
    out += "        public static ulong TypeHash => " + hex(t.hash) + ";\n";
    out += "        public static ulong LayoutHash => " + hex(layout_fingerprint(t)) + ";\n";
    out += "        public static string TelemetryName => \"" + std::string(t.name) + "\";\n";
    out += "        public static uint SchemaVersion => " + std::to_string(t.version) + "u;\n";
    out += "        public static Jage.TelemetryCategory Category => Jage.TelemetryCategory." + telemetry_category_cs(t.telemetry_category) + ";\n";
    for (const Field& f : t.fields) {
        std::string attrs;
        if (f.hidden) attrs += " [Jage.Hidden]";
        if (f.has_min && f.has_max) attrs += " [Jage.Range(" + literal(f.min) + ", " + literal(f.max) + ")]";
        else if (f.has_min) attrs += " [Jage.Min(" + literal(f.min) + ")]";
        else if (f.has_max) attrs += " [Jage.Max(" + literal(f.max) + ")]";
        const std::string ty = cs_type(f, f.kind, f.type);
        const std::string doc = f.doc.empty() ? std::string() : summary("        ", f.doc);
        if (f.count > 1) {
            for (std::uint32_t k = 0; k < f.count; ++k)
                out += doc + "        [FieldOffset(" + std::to_string(f.offset + k * f.size) + ")]" + attrs + " public " + ty + " " + std::string(f.name) + std::to_string(k) + ";\n";
        } else {
            out += doc + "        [FieldOffset(" + std::to_string(f.offset) + ")]" + attrs + " public " + ty + " " + ident(f.name) + ";\n";
        }
    }
    emit_cs_constructors(out, t, defaults);
    const std::string recorder_cls = (module.empty() ? std::string() : pascal(module)) + "TelemetryEvents";
    out += "        public readonly string ToTelemetryJson() => " + recorder_cls + ".ToJson(in this);\n";
    out += "        public readonly bool Record() => " + recorder_cls + ".Record(in this);\n";
    out += "    }\n\n";
}

void emit_cs_telemetry_recorder(std::string& out, const std::vector<const Type*>& telemetry_types, std::string_view module = {}) {
    if (telemetry_types.empty()) return;
    out += "    /// <summary>Generated typed telemetry recording surface (manual 51).</summary>\n";
    out += "    public static class " + (module.empty() ? std::string() : pascal(module)) + "TelemetryEvents\n    {\n";
    for (const Type* t : telemetry_types) {
        const std::string name(t->name);
        out += "        public static string ToJson(in " + name + " value)\n        {\n";
        out += "            using var buffer = new global::System.IO.MemoryStream();\n";
        out += "            using (var w = new global::System.Text.Json.Utf8JsonWriter(buffer))\n            {\n";
        out += "                w.WriteStartObject();\n";
        out += "                w.WriteNumber(\"$v\", " + std::to_string(t->version) + "u);\n";
        for (const Field& f : t->fields) {
            out += "                w.WritePropertyName(\"" + std::string(f.name) + "\");\n";
            if (f.count > 1) {
                out += "                w.WriteStartArray();\n";
                for (std::uint32_t k = 0; k < f.count; ++k)
                    emit_cs_json_value(out, f, f.kind, f.type, "value." + std::string(f.name) + std::to_string(k), "                ");
                out += "                w.WriteEndArray();\n";
            } else {
                emit_cs_json_value(out, f, f.kind, f.type, "value." + ident(f.name), "                ");
            }
        }
        out += "                w.WriteEndObject();\n";
        out += "            }\n";
        out += "            return global::System.Text.Encoding.UTF8.GetString(buffer.ToArray());\n";
        out += "        }\n\n";
        out += "        public static bool Record(in " + name + " value) => global::Jage.Telemetry.RecordJson(\"" + name + "\", ToJson(in value));\n\n";
    }
    out += "    }\n\n";
}

}  // namespace

std::uint64_t layout_fingerprint(const Type& t) noexcept {
    std::uint64_t h = core::fnv1a64(t.name);
    auto mix = [&h](std::uint64_t v) { h = core::hash_combine(h, v); };
    mix(t.size);
    mix(t.align);
    for (const Field& f : t.fields) {
        mix(core::fnv1a64(f.name));
        mix(static_cast<std::uint64_t>(f.kind));
        mix(f.offset);
        mix(f.size);
        mix(f.count);
        mix(f.type);
        mix(static_cast<std::uint64_t>(f.element));
        mix(f.element_size);
        const std::uint64_t nested = f.kind == Kind::Struct || f.element == Kind::Struct ? f.type : 0;
        if (nested != 0 && nested != t.hash)
            if (const Type* n = find_type(nested)) mix(layout_fingerprint(*n));
    }
    for (const EnumEntry& e : t.enum_entries) {
        mix(core::fnv1a64(e.name));
        mix(static_cast<std::uint64_t>(e.value));
    }
    return h;
}

// Of one module; with an empty name the engine's and a game's, whose build has no assembly of its own for a module's types.
static bool written(std::string_view of, std::string_view module) {
    if (!module.empty()) return of == module;
    return std::ranges::none_of(core::modules(), [&](const core::ModuleIdentity& m) { return m.name == of; });
}

// The declared systems as data: one constant per JAGE_SYSTEM and the list of them (a C# system can take its rate and access from one, SystemBuilder.From).
static void docs_csharp_systems(std::string& out, std::string_view module) {
    out += "\nnamespace Jage.Systems\n{\n    public static class " + (module.empty() ? std::string() : pascal(module)) + "Declared\n    {\n";
    std::vector<std::string> names;
    std::set<std::string> used;
    for (const SystemType* sys : systems()) {
        if (sys->internal || sys->script || !written(sys->module, module)) continue;
        std::string id = pascal(sys->name);
        if (!used.insert(id).second) { id += "_" + hex(sys->hash).substr(2, 8); used.insert(id); }
        out += "        public static readonly Jage.DeclaredSystem " + ident(id) + " = new(\"" + std::string(sys->name) + "\", " + hex(sys->hash) + ", \"" + std::string(sys->subsystem) +
               "\", Jage.SystemGroup." + group_cs(sys->group) + ", " + std::to_string(sys->hz) + ", " + std::to_string(sys->phase) + ", " + std::to_string(sys->order) + ", " +
               hash_array(sys->reads) + ", " + hash_array(sys->writes) + ");\n";
        names.push_back(ident(id));
    }
    out += "        public static readonly Jage.DeclaredSystem[] All =\n        {\n";
    for (const std::string& n : names) out += "            " + n + ",\n";
    out += "        };\n    }\n}\n";
}

// The enums, structs and declared systems written() picks.
static void csharp_types(std::string& out, std::string_view module) {
    out += "namespace Jage.Components\n{\n";
    std::unordered_map<std::uint64_t, std::uint32_t> enum_sizes;
    for (const Type* t : types())
        for (const Field& f : t->fields)
            if (f.kind == Kind::Enum) enum_sizes.emplace(f.type, f.size);
            else if (f.kind == Kind::Buffer && f.element == Kind::Enum) enum_sizes.emplace(f.type, f.element_size);
    for (const Type* t : types()) {
        if (t->internal || t->enum_entries.empty() || !written(t->module, module)) continue;
        out += summary("    ", t->doc.empty() ? "The values of the schema enum " + std::string(t->name) + "." : std::string(t->doc));
        out += "    public enum " + std::string(t->name) + " : " + underlying(*t, enum_sizes) + "\n    {\n";
        for (const auto& e : t->enum_entries) out += "        " + ident(e.name) + " = " + std::to_string(e.value) + ",\n";
        out += "    }\n\n";
    }
    std::vector<const Type*> telemetry_types;
    for (const Type* t : types()) {
        if (!t->enum_entries.empty() || t->internal || !written(t->module, module)) continue;
        if (t->is_telemetry) { telemetry_types.push_back(t); continue; }
        if (t->name == "ContentHash") out += "}\n\nnamespace Jage\n{\n";
        const std::string what = t->is_component ? "component" : t->is_event ? "event" : "schema type";
        const std::string listed = t->is_component ? " (the engine's docs/api/components.md lists its fields)" : t->is_event ? " (the engine's docs/api/events.md lists its fields)" : "";
        std::string head = t->doc.empty() ? "The " + std::string(t->name) + " " + what : std::string(t->doc);
        if (!head.ends_with('.')) head += '.';
        out += summary("    ", head + " Schema version " + std::to_string(t->version) +
                                   ", " + std::to_string(t->size) + " bytes" + listed + ".");
        out += "    [StructLayout(LayoutKind.Explicit, Size = " + std::to_string(t->size) + ")]\n";
        out += "    [Jage.Schema(\"" + std::string(t->name) + "\", Version = " + std::to_string(t->version) + ", Hash = " + hex(t->hash) +
               (t->is_component ? ", Component = true" : "") + (t->is_event ? ", Event = true, Route = Jage.EventRoute." + route_name(t->route) : "") + (t->admission ? ", Admission = true" : "") + ")]\n";
        if (t->carry_on_handover) out += "    [Jage.CarryOnHandover]\n";
        else if (t->not_saved) out += "    [Jage.NotSaved]\n";
        const Defaults defaults = defaults_of(*t);
        out += emit_cs_changes(*t, defaults);
        out += "    public partial struct " + std::string(t->name) + (t->is_component ? (t->enableable ? " : Jage.IComponent, Jage.IEnableable" : " : Jage.IComponent") : t->is_event ? " : Jage.IEvent" : " : Jage.ISchemaType") + "\n    {\n";
        out += "        public static ulong TypeHash => " + hex(t->hash) + ";\n";
        out += "        public static ulong LayoutHash => " + hex(layout_fingerprint(*t)) + ";\n";
        for (std::size_t i = 0; i < t->fields.size(); ++i) {
            const Field& f = t->fields[i];
            std::string attrs;
            if (f.replicated) attrs += " [Jage.Replicated]";
            if (f.predicted) attrs += " [Jage.Predicted]";
            if (f.interpolated) attrs += " [Jage.Interpolated]";
            if (f.send_to == schema::ReplicateTo::Owner) attrs += " [Jage.OwnerOnly]";
            if (f.send_to == schema::ReplicateTo::NonOwner) attrs += " [Jage.NonOwnerOnly]";
            if (f.not_sent) attrs += " [Jage.NotSent]";
            if (f.not_saved) attrs += " [Jage.NotSaved]";
            if (!f.keyed.empty()) attrs += " [Jage.Keyed(\"" + std::string(f.keyed) + "\")]";
            if (f.hidden) attrs += " [Jage.Hidden]";
            if (f.ecef) attrs += " [Jage.Ecef]";
            if (f.has_min && f.has_max) attrs += " [Jage.Range(" + literal(f.min) + ", " + literal(f.max) + ")]";
            else if (f.has_min) attrs += " [Jage.Min(" + literal(f.min) + ")]";
            else if (f.has_max) attrs += " [Jage.Max(" + literal(f.max) + ")]";
            if (f.quant.stepped()) attrs += " [Jage.Quantized(" + literal(f.quant.precision) + ")]";
            else if (f.quant.active()) attrs += " [Jage.Quantized(" + std::to_string(f.quant.bits) + ", " + literal(f.quant.min) + ", " + literal(f.quant.max) + ")]";
            if (f.period > 0) attrs += " [Jage.Period(" + literal(f.period) + ")]";
            const std::string ty = cs_type(f, f.kind, f.type);
            const std::string doc = f.doc.empty() ? std::string() : summary("        ", f.doc);
            if (f.count > 1) {
                for (std::uint32_t k = 0; k < f.count; ++k)
                    out += doc + "        [FieldOffset(" + std::to_string(f.offset + k * f.size) + ")]" + attrs + " public " + ty + " " + std::string(f.name) + std::to_string(k) + ";\n";
            } else {
                out += doc + "        [FieldOffset(" + std::to_string(f.offset) + ")]" + attrs + " public " + ty + " " + ident(f.name) + ";\n";
            }
            if (f.kind == Kind::Buffer) {
                out += "        public static Jage.FieldRef " + std::string(f.name) + "Field => new(" + hex(t->hash) + ", " + std::to_string(i) + ");\n";
            } else if (t->is_component && f.count == 1 && !f.read_only) {
                const char* kind_name = nullptr;
                int comps = 1;
                switch (f.kind) {
                    case Kind::Bool: kind_name = "Bool"; break;
                    case Kind::I8: kind_name = "I8"; break;
                    case Kind::I16: kind_name = "I16"; break;
                    case Kind::I32: kind_name = "I32"; break;
                    case Kind::U8: kind_name = "U8"; break;
                    case Kind::U16: kind_name = "U16"; break;
                    case Kind::U32: kind_name = "U32"; break;
                    case Kind::F32: kind_name = "F32"; break;
                    case Kind::F64: kind_name = "F64"; break;
                    case Kind::Vec2: kind_name = "Vec2"; comps = 2; break;
                    case Kind::Vec3: kind_name = "Vec3"; comps = 3; break;
                    case Kind::Vec4: kind_name = "Vec4"; comps = 4; break;
                    case Kind::Quat: kind_name = "Quat"; comps = 4; break;
                    case Kind::Color: kind_name = "Color"; comps = 4; break;
                    default: break;
                }
                if (kind_name != nullptr) {
                    const std::string prop = std::string(f.name) + "Field";
                    bool clash = false;
                    for (const Field& other : t->fields) if (other.name == prop) { clash = true; break; }
                    if (!clash)
                        out += "        public static Jage.FieldRef<" + ty + "> " + prop + " => new(" + hex(t->hash) + ", " + std::to_string(f.offset) + "u, Jage.Native.Kind." + kind_name + ", " + std::to_string(comps) + ");\n";
                }
            }
        }
        emit_cs_constructors(out, *t, defaults);
        out += "    }\n\n";
        if (t->name == "ContentHash") out += "}\n\nnamespace Jage.Components\n{\n";
    }
    std::sort(telemetry_types.begin(), telemetry_types.end(), [](const Type* a, const Type* b) { return a->name < b->name; });
    for (const Type* t : telemetry_types) emit_cs_telemetry_struct(out, *t, module);
    emit_cs_telemetry_recorder(out, telemetry_types, module);
    out += "}\n";
    docs_csharp_systems(out, module);
}

// What a library compares with the engine that starts it; the names are read for a refusal alone.
static void docs_csharp_layouts(std::string& out) {
    std::string pairs, names;
    for (const Type* t : types()) {
        // a container of C++ has the size of its platform's pointers, and C# reads no such type's memory
        if (!t->enum_entries.empty() || t->internal || !t->relocatable || !written(t->module, {})) continue;
        pairs += "            " + hex(t->hash) + ", " + hex(layout_fingerprint(*t)) + ",\n";
        names += (names.empty() ? "" : " ") + std::string(t->name);
    }
    out += "\nnamespace Jage.Native\n{\n    /// <summary>The layouts this library was generated for: the type hash and the layout hash of every engine type.</summary>\n"
           "    internal static class SurfaceLayouts\n    {\n        public static System.ReadOnlySpan<ulong> Pairs =>\n        [\n" + pairs +
           "        ];\n        public static System.ReadOnlySpan<byte> Names => \"" + names + "\"u8;\n    }\n}\n";
}

void docs_csharp(std::string& out) {
    out += "// <auto-generated> by `jage csharp` and `jage docs` from the schema registry; do not edit. </auto-generated>\n"
           "// Layouts match the C++ declarations byte for byte (manual chapter 22).\n"
           "using System.Runtime.InteropServices;\n\n"
           "namespace Jage\n{\n";
    struct Value { const char* name; const char* scalar; const char* fields; const char* doc; };
    for (const Value& v : {Value{"Vec2", "float", "x, y", "A 2D vector of floats."}, Value{"Vec3", "float", "x, y, z", "A 3D vector of floats: a position, direction or scale."},
                           Value{"Vec4", "float", "x, y, z, w", "A 4D vector of floats."}, Value{"Quat", "float", "x, y, z, w", "A rotation as a unit quaternion of floats (x, y, z, w)."},
                           Value{"Color", "float", "r, g, b, a", "A linear RGBA colour of floats."}, Value{"Vec3d", "double", "x, y, z", "A 3D vector of doubles (world positions far from the origin)."},
                           Value{"Quatd", "double", "x, y, z, w", "A rotation as a unit quaternion of doubles."}, Value{"StringId", "ulong", "hash", "An interned string, stored as its hash."},
                           Value{"EntityRef", "ulong", "id", "A reference to an entity in a component field; converts to and from Entity."},
                           Value{"AssetRef", "ulong", "id", "A reference to a project asset by id (Assets.Find)."},
                           Value{"LocalizedString", "ulong", "term", "A localised text: the term of the project's string table."},
                           Value{"LocalizedAsset", "ulong", "term", "A localised asset: the term of the project's asset table."}})
        out += summary("    ", v.doc) + "    [StructLayout(LayoutKind.Sequential)]\n    public partial struct " + v.name + " { public " + v.scalar + " " + v.fields + "; }\n\n";
    out += "}\n\n";
    csharp_types(out, {});
    docs_csharp_layouts(out);
}

bool csharp_module(std::string_view module, std::string& out) {
    const auto declares = [&](const auto* t) { return !t->internal && t->module == module; };
    if (module.empty() || (std::none_of(types().begin(), types().end(), declares) && std::none_of(systems().begin(), systems().end(), declares))) return false;
    out += "// <auto-generated> by `jage csharp --module " + std::string(module) + "` from the schema registry; do not edit. </auto-generated>\n"
           "// Layouts match the C++ declarations byte for byte (manual chapter 22).\n"
           "#nullable enable annotations\n"
           "using System.Runtime.InteropServices;\n\n";
    // a game checks the layouts at its start: the assembly may be older or newer than the engine that runs it
    std::string pascal;
    for (const char c : module) {
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'), digit = c >= '0' && c <= '9';
        if (!letter && !digit) { pascal += '_'; continue; }
        pascal += (pascal.empty() || pascal.back() == '_') && c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    }
    std::erase(pascal, '_');
    const std::string layouts = "Module" + pascal + "Layouts";
    out += "[assembly: Jage.EngineModule(typeof(Jage.Components." + layouts + "))]\n\n";
    csharp_types(out, module);
    out += "namespace Jage.Components\n{\n    /// <summary>Compares the types of the module " + std::string(module) + " with the running engine's before a game that uses them starts.</summary>\n    public sealed class " + layouts +
           " : Jage.IEngineModule\n    {\n        public string? Register()\n        {\n";
    for (const Type* t : types())
        if (declares(t) && t->enum_entries.empty()) {
            // a type of a client's, a server's or an editor's library is absent where that library is
            const bool everywhere = t->place == LibraryPlace::Everywhere;
            const std::string schema = "Jage.Schema<" + std::string(t->name) + ">.";
            out += "            if (" + (everywhere ? "!" + schema + "LayoutMatches" : schema + "IsDeclared && !" + schema + "LayoutMatches") + ") return \"the engine has the module's type " + std::string(t->name) + " in another layout" +
                   (everywhere ? " or not at all" : "") + ": build with the engine module " + std::string(module) + " this package brings\";\n";
        }
    out += "            return null;\n        }\n    }\n}\n";
    return true;
}

void docs_telemetry_csharp(std::string& out, bool include_internal) {
    out += "// <auto-generated> by `jage telemetry generate --csharp` from the schema registry; do not edit. </auto-generated>\n"
           "using System.Runtime.InteropServices;\n\n"
           "namespace Jage.Components\n{\n";
    std::vector<const Type*> telemetry_types;
    for (const Type* t : types())
        if (t->is_telemetry && (include_internal || !t->internal)) telemetry_types.push_back(t);
    std::sort(telemetry_types.begin(), telemetry_types.end(), [](const Type* a, const Type* b) { return a->name < b->name; });
    for (const Type* t : telemetry_types) emit_cs_telemetry_struct(out, *t);
    emit_cs_telemetry_recorder(out, telemetry_types);
    out += "}\n";
}

}  // namespace jage::schema

JAGE_DOCS_SECTION("Jage.Components.g.cs", &jage::schema::docs_csharp);
