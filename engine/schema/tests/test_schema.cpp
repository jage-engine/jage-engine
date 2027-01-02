#include "jage/core/diagnostics.hpp"
#include "jage/core/docs.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/schema/intern.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "testing.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <span>

namespace s = jage::schema;
namespace j = jage::core::json;

enum class Team : std::uint8_t { Red = 0, Blue = 1 };
JAGE_ENUM(Team, {"Red", 0}, {"Blue", 1});

struct MeshTag { static constexpr std::string_view name = "mesh"; };

struct Socket { s::Vec3 offset{}; s::StringId name{}; };
JAGE_STRUCT(Socket, 1) { JAGE_FIELD(offset); JAGE_FIELD(name); }

struct HashContainer { jage::core::ContentHash value; s::Buffer<jage::core::ContentHash> history; };
JAGE_STRUCT(HashContainer, 1) { JAGE_FIELD(value); JAGE_FIELD(history); }

struct Health { float hp = 100; float max = 100; Team team = Team::Red; };
JAGE_COMPONENT(Health, 2) { JAGE_FIELD(hp).range(0, 1000).doc("hit points").replicated(); JAGE_FIELD(max); JAGE_FIELD(team); }
JAGE_MIGRATION(Health, 1)(j::Value& v) {
    if (auto* old = v.find("hitpoints")) { v.set("hp", *old); v.erase("hitpoints"); }
}

struct Rig {
    s::Vec3 position{};
    s::Quat rotation{};
    s::EntityRef parent{};
    s::AssetRef<MeshTag> mesh{};
    float weights[3] = {1, 0, 0};
    s::Buffer<Socket> sockets{};
    s::Buffer<std::int32_t> ids{};
};
JAGE_COMPONENT(Rig, 1) {
    JAGE_FIELD(position); JAGE_FIELD(rotation); JAGE_FIELD(parent); JAGE_FIELD(mesh);
    JAGE_FIELD(weights).range(0, 1); JAGE_FIELD(sockets); JAGE_FIELD(ids).hidden();
}

JAGE_TEST(declare, registry_knows_types_fields_and_hashes) {
    const s::Type* h = s::find_type("Health");
    JAGE_CHECK(h != nullptr && h->is_component && h->version == 2 && h->size == sizeof(Health));
    JAGE_CHECK(h->fields.size() == 3 && h->fields[0].name == "hp" && h->fields[0].kind == s::Kind::F32);
    JAGE_CHECK(h->fields[0].has_min && h->fields[0].max == 1000 && h->fields[0].replicated);
    JAGE_CHECK(h->fields[2].kind == s::Kind::Enum && s::find_type(h->fields[2].type)->name == "Team");
    JAGE_CHECK(s::find_type(jage::core::fnv1a64("Health")) == h);
    const s::Type* r = s::find_type("Rig");
    JAGE_CHECK(r != nullptr && r->fields[4].count == 3 && r->fields[5].kind == s::Kind::Buffer && r->fields[5].element == s::Kind::Struct);
    JAGE_CHECK(r->fields[3].kind == s::Kind::AssetRef && r->fields[3].type == jage::core::fnv1a64("mesh"));
    JAGE_CHECK(s::find_type("Socket") != nullptr && !s::find_type("Socket")->is_component);
    JAGE_CHECK(s::find_type("Team")->enum_entries.size() == 2);
}

JAGE_TEST(declare, content_hash_is_a_nested_struct_in_the_root_csharp_namespace) {
    const s::Type* type = s::find_type("ContentHash");
    JAGE_CHECK(type != nullptr && !type->is_component && type->size == 16);
    JAGE_CHECK(type->fields.size() == 2);
    JAGE_CHECK(type->fields[0].name == "high" && type->fields[0].kind == s::Kind::U64 && type->fields[0].offset == 0);
    JAGE_CHECK(type->fields[1].name == "low" && type->fields[1].kind == s::Kind::U64 && type->fields[1].offset == 8);
    std::string cs;
    s::docs_csharp(cs);
    const std::size_t definition = cs.find("public partial struct ContentHash : Jage.ISchemaType");
    JAGE_CHECK(definition != std::string::npos);
    JAGE_CHECK(cs.rfind("namespace Jage\n", definition) > cs.rfind("namespace Jage.Components\n", definition));
    JAGE_CHECK(cs.find("[FieldOffset(0)] public ulong high;", definition) != std::string::npos);
    JAGE_CHECK(cs.find("[FieldOffset(8)] public ulong low;", definition) != std::string::npos);
    JAGE_CHECK(cs.find("public Jage.ContentHash value;") != std::string::npos);
    JAGE_CHECK(cs.find("public Jage.DynamicBuffer<Jage.ContentHash> history;") != std::string::npos);
}

JAGE_TEST(json, writes_schema_order_and_round_trips) {
    Rig rig;
    rig.position = {1, 2, 3};
    rig.parent.id = 42;
    rig.mesh.id = 7;
    rig.sockets.push_back(Socket{{0, 1, 0}, s::intern("hand")});
    rig.ids = {5, 6};
    const s::Type& t = *s::find_type("Rig");
    const std::string text = j::write(s::to_json(t, &rig));
    JAGE_CHECK(text.find("\"position\": [\n    1.0,\n    2.0,\n    3.0\n  ]") != std::string::npos);
    JAGE_CHECK(text.find("\"parent\": \"42\"") != std::string::npos);
    JAGE_CHECK(text.find("\"name\": \"hand\"") != std::string::npos);
    JAGE_CHECK(text.find("$v") == std::string::npos);  // version 1 is not stamped
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    Rig back;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::from_json(t, v, &back, issues));
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(back.position.z == 3 && back.parent.id == 42 && back.mesh.id == 7);
    JAGE_CHECK(back.sockets.size() == 1 && s::intern_text(back.sockets[0].name) == "hand" && back.sockets[0].offset.y == 1);
    JAGE_CHECK(back.ids.size() == 2 && back.ids[1] == 6 && back.weights[0] == 1);
    Health h;
    h.team = Team::Blue;
    const std::string ht = j::write(s::to_json(*s::find_type("Health"), &h));
    JAGE_CHECK(ht.find("\"$v\": 2") != std::string::npos && ht.find("\"team\": \"Blue\"") != std::string::npos);
}

struct GivenPart { float time = 0; };
JAGE_STRUCT(GivenPart, 2) { JAGE_FIELD(time); }
JAGE_MIGRATION(GivenPart, 1)(j::Value& v) {
    if (const auto* old = v.find("time")) v.set("time", j::Value(old->as_double() * 10));
}
struct GivenOwner { float size = 1; s::Buffer<GivenPart> parts{}; };
JAGE_COMPONENT(GivenOwner, 1) { JAGE_FIELD(size); JAGE_FIELD(parts); }

JAGE_TEST(migrate, a_value_a_caller_gives_is_stamped_and_a_files_is_not) {
    const s::Type& t = *s::find_type("GivenOwner");
    const auto parsed = [](const char* text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; };
    const auto reads = [&](const j::Value& v, float first, float second) {
        GivenOwner o;
        std::vector<s::Issue> issues;
        return s::from_json(t, v, &o, issues) && issues.empty() && o.parts.size() == 2 && o.parts[0].time == first && o.parts[1].time == second;
    };
    const char* text = R"({"parts": [{"time": 2}, {"$v": 1, "time": 3}]})";
    j::Value v = parsed(text), held = parsed(text);
    JAGE_CHECK(reads(v, 20, 30));
    JAGE_CHECK(s::stamp_version(t, v) && reads(v, 2, 30) && !s::stamp_version(t, v));
    // a value named as the first version's stays one, also when a command stamps it afterwards
    JAGE_CHECK(s::stamp_version(t, held, s::Unstamped::First) && !s::stamp_version(t, held) && reads(held, 20, 30));
    // the value of one field by its path: a whole list, one entry, a number inside an entry
    j::Value list = parsed(R"([{"time": 4}])"), entry = parsed(R"({"time": 4})"), number(4.0);
    JAGE_CHECK(s::stamp_field_version(t, "parts", list) && list.as_array()[0].find("$v")->as_int() == 2);
    JAGE_CHECK(s::stamp_field_version(t, "parts.1", entry) && entry.find("$v")->as_int() == 2);
    JAGE_CHECK(!s::stamp_field_version(t, "parts.1.time", number) && !s::stamp_field_version(t, "none", entry));
}

JAGE_TEST(migrate, ladder_runs_and_defaults_fill_missing_fields) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse("{\"hitpoints\": 40}", v, e));  // version 1 file: no $v, old field name
    Health h;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::from_json(*s::find_type("Health"), v, &h, issues));
    JAGE_CHECK(h.hp == 40 && h.max == 100 && h.team == Team::Red);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(j::parse("{\"$v\": 9, \"hp\": 1}", v, e));
    JAGE_CHECK(s::from_json(*s::find_type("Health"), v, &h, issues));
    JAGE_CHECK(issues.size() == 1 && !issues[0].error);  // newer version: warning, data kept
}

// Bug: what a type does not declare was gone once a value had passed through it.
JAGE_TEST(json, undeclared_values_go_back_to_their_places) {
    const auto parse = [](std::string_view text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; };
    std::vector<s::Issue> issues;
    const auto through = [&](const j::Value& in) {
        Rig r;
        issues.clear();
        JAGE_CHECK(s::from_json(*s::find_type("Rig"), in, &r, issues));
        return s::to_json(*s::find_type("Rig"), &r);
    };
    const auto names = [](const j::Value& v) { std::string out; for (const auto& [key, value] : v.as_object()) out += key + " "; return out; };
    const j::Value given = parse(R"({"first": 1, "position": [1, 2, 3], "drag": 0.5, "tags": ["a"], "weights": [1, 0, 0],
        "sockets": [{"offset": [0, 0, 0], "tint": [1, 0, 0], "name": "hand"}, {"offset": [0, 1, 0], "name": "foot"}], "ids": [4], "last": null})");
    j::Value value = through(given);
    std::string said;
    for (const s::Issue& i : issues) said += i.field + (i.unknown_field && !i.error ? " " : "! ");
    JAGE_CHECK(said == "sockets[0].tint first drag tags last ");
    JAGE_CHECK(s::carry_unknown(*s::find_type("Rig"), given, value).empty());
    JAGE_CHECK(names(value) == "first position drag tags rotation parent mesh weights sockets ids last ");
    JAGE_CHECK(names(value.find("sockets")->as_array()[0]) == "offset tint name " && names(value.find("sockets")->as_array()[1]) == "offset name " && j::write_line(*value.find("tags")) == j::write_line(*given.find("tags")));
    // what the value has itself stays
    j::Value own = parse(R"({"drag": 2, "sockets": [{"name": "hand", "tint": [0, 0, 1]}, {"name": "foot"}]})");
    JAGE_CHECK(s::carry_unknown(*s::find_type("Rig"), given, own).empty() && own.find("drag")->as_int() == 2 && own.find("last") != nullptr);
    JAGE_CHECK(own.find("sockets")->as_array()[0].find("tint")->as_array()[2].as_int() == 1 && own.find("sockets")->as_array()[1].find("tint") == nullptr);
    // a list's elements take theirs along: each case names an element and its mark, "-" without one, then what went
    const j::Value list = parse(R"({"sockets": [{"name": "a", "tint": 1}, {"name": "b", "tint": 2}, {"name": "c"}, {"name": "c", "tint": 4}]})");
    const auto after = [&](std::string_view sockets) {
        j::Value to = through(parse("{\"sockets\": " + std::string(sockets) + "}"));
        const std::vector<std::string> lost = s::carry_unknown(*s::find_type("Rig"), list, to);
        std::string out;
        for (const j::Value& e : to.find("sockets")->as_array()) { const j::Value* tint = e.find("tint"); out += e.find("name")->as_string() + (tint != nullptr ? std::to_string(tint->as_int()) : "-") + " "; }
        for (const std::string& path : lost) out += path + " ";
        return out;
    };
    JAGE_CHECK(after(R"([{"name": "b"}, {"name": "a"}, {"name": "c"}, {"name": "c"}])") == "b2 a1 c- c4 ");                     // moved
    JAGE_CHECK(after(R"([{"name": "b"}, {"name": "c"}, {"name": "c"}])") == "b2 c- c4 sockets[0].tint ");                      // the first deleted
    JAGE_CHECK(after(R"([{"name": "x"}, {"name": "a"}, {"name": "b"}, {"name": "c"}, {"name": "c"}])") == "x- a1 b2 c- c4 ");  // one put in front
    JAGE_CHECK(after(R"([{"name": "b"}, {"name": "c"}, {"name": "c"}, {"name": "x"}])") == "b2 c- c4 x- sockets[0].tint ");    // deleted and put in
    JAGE_CHECK(after(R"([{"name": "a"}, {"name": "b", "offset": [1, 0, 0]}, {"name": "c"}, {"name": "c"}])") == "a1 b2 c- c4 ");  // a value of one changed
    // of two equal elements one went: which, no one can tell, and the one next to the unchanged start keeps its place
    JAGE_CHECK(after(R"([{"name": "a"}, {"name": "b"}, {"name": "c"}])") == "a1 b2 c- sockets[3].tint ");
    JAGE_CHECK(after(R"([{"name": "c"}, {"name": "c"}, {"name": "b"}, {"name": "a"}])") == "c- c4 b2 a1 ");                     // turned round
    // the value of one field: a list, and one element of it
    j::Value cells = parse(R"([{"name": "b"}])"), cell = parse(R"({"name": "z"})");
    JAGE_CHECK(s::carry_unknown_field(*s::find_type("Rig"), "sockets", *list.find("sockets"), cells) == std::vector<std::string>({"sockets[0].tint", "sockets[3].tint"}) && cells.as_array()[0].find("tint")->as_int() == 2);
    JAGE_CHECK(s::carry_unknown_field(*s::find_type("Rig"), "sockets.0", list.find("sockets")->as_array()[0], cell).empty() && cell.find("tint")->as_int() == 1);
    // an older value climbs first: the ladder's old name is no unknown field
    Health h;
    issues.clear();
    const j::Value older = parse(R"({"hitpoints": 40, "armour": 3})");
    JAGE_CHECK(s::from_json(*s::find_type("Health"), older, &h, issues) && issues.size() == 1 && issues[0].field == "armour");
    j::Value climbed = s::to_json(*s::find_type("Health"), &h);
    JAGE_CHECK(s::carry_unknown(*s::find_type("Health"), older, climbed).empty() && names(climbed) == "$v armour hp max team ");
}

JAGE_TEST(validate, errors_name_type_field_and_reason) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse("{\"$v\": 2, \"hp\": 5000, \"team\": \"Green\", \"bogus\": 1}", v, e));
    Health h;
    std::vector<s::Issue> issues;
    JAGE_CHECK(!s::from_json(*s::find_type("Health"), v, &h, issues));
    JAGE_CHECK(issues.size() == 3);
    JAGE_CHECK(issues[0].type == "Health" && issues[0].field == "hp" && issues[0].message.find("maximum") != std::string::npos);
    JAGE_CHECK(issues[1].field == "team" && issues[1].error);
    JAGE_CHECK(issues[2].field == "bogus" && !issues[2].error);
    JAGE_CHECK(h.max == 100);  // the rest is usable
    Health good;
    issues.clear();
    JAGE_CHECK(s::validate(*s::find_type("Health"), &good, issues) && issues.empty());
    good.hp = -1;
    JAGE_CHECK(!s::validate(*s::find_type("Health"), &good, issues));
}

JAGE_TEST(declare, csharp_surface_is_generated_with_explicit_offsets) {
    std::string cs;
    s::docs_csharp(cs);
    JAGE_CHECK(cs.find("public partial struct Health : Jage.IComponent") != std::string::npos);
    JAGE_CHECK(cs.find("[FieldOffset(0)] [Jage.Replicated] [Jage.Range(0, 1000)] public float hp;") != std::string::npos);
    JAGE_CHECK(cs.find("public enum Team : byte") != std::string::npos && cs.find("Blue = 1,") != std::string::npos);
    JAGE_CHECK(cs.find("public Jage.DynamicBuffer<Socket> sockets;") != std::string::npos);
    JAGE_CHECK(cs.find("public float weights2;") != std::string::npos);
}

JAGE_TEST(declare, a_generated_type_starts_from_its_registered_defaults) {
    std::string cs;
    s::docs_csharp(cs);
    const auto type = [&cs](std::string_view name) {
        const std::size_t at = cs.find("public partial struct " + std::string(name) + " :"), from = cs.rfind("StructLayout", at);
        return at == std::string::npos ? std::string() : cs.substr(from, cs.find("\n    }\n", at) - from);
    };
    const std::string starts = type("Starts"), blank = type("Blank");
    std::printf("%s\n", starts.c_str());
    // the members that are not 0 alone, a nested struct's as the outer type registers them, a buffer with its inline capacity
    JAGE_CHECK(starts.find("        public Starts()\n        {\n            this = default;\n            @in = 1f;\n            on = true;\n            lean = Lean.Left;\n            least = -5;\n"
                           "            fraction = 0.1d;\n            tint = new() { r = 1f, b = 0.5f, a = 1f };\n            patch.size = 3f;\n"
                           "            patches0.at = new() { y = 1f };\n            patches0.size = 2f;\n            patches1.at = new() { y = 1f };\n            patches1.size = 2f;\n"
                           "            global::System.Runtime.CompilerServices.Unsafe.Add(ref global::System.Runtime.CompilerServices.Unsafe.As<Jage.DynamicBuffer<int>, uint>(ref ids), 3) = 6;\n        }\n") != std::string::npos);
    JAGE_CHECK(starts.find("public Starts(Jage.FromJson fromJson = default) { this = default; }") != std::string::npos && starts.find("public readonly Jage.FromJson FromJson => default;") != std::string::npos);
    JAGE_CHECK(starts.find("[Jage.NewDefaults(\"in\", \"0\", \"1f\", \"on\", \"false\", \"true\", \"lean\", \"Lean.Level\", \"Lean.Left\"") != std::string::npos);
    JAGE_CHECK(starts.find("\"tint\", \"default\", \"new() { r = 1f, b = 0.5f, a = 1f }\", \"patch.size\", \"0\", \"3f\", \"patches0.at\"") != std::string::npos);
    // nothing to set: `new` and `default` are the same
    JAGE_CHECK(!blank.empty() && blank.find("Blank(") == std::string::npos && blank.find("NewDefaults") == std::string::npos);
}

enum class Lean : std::int8_t { Left = -1, Level = 0, Right = 1 };
JAGE_ENUM(Lean, {"Left", -1}, {"Level", 0}, {"Right", 1});
struct Patch { s::Vec3 at{0, 1, 0}; float size = 2; };
JAGE_STRUCT(Patch, 1) { JAGE_FIELD(at); JAGE_FIELD(size); }
struct Starts {
    float in = 1;  // a C# keyword
    std::uint8_t level = 0;
    bool on = true;
    Lean lean = Lean::Left;
    std::int64_t least = -5;
    double fraction = 0.1;
    s::Color tint{1, 0, 0.5f, 1};
    Patch patch{{0, 0, 0}, 3};
    Patch patches[2];
    s::Buffer<std::int32_t, 6> ids;
};
JAGE_COMPONENT(Starts, 1) {
    JAGE_FIELD(in); JAGE_FIELD(level); JAGE_FIELD(on); JAGE_FIELD(lean); JAGE_FIELD(least);
    JAGE_FIELD(fraction); JAGE_FIELD(tint); JAGE_FIELD(patch); JAGE_FIELD(patches); JAGE_FIELD(ids);
}
struct Blank { float x = 0; std::uint32_t n[2] = {}; };
JAGE_COMPONENT(Blank, 1) { JAGE_FIELD(x); JAGE_FIELD(n); }

// Two modules, or a module and the engine, that declare one name: the first keeps it and the message names both owners.
struct Twice { float value = 1; };
void describe_twice(s::Builder<Twice>& b) { b.internal(); JAGE_FIELD(value); }

JAGE_TEST(declare, a_linked_type_whose_name_another_owner_holds_is_refused_with_both) {
    std::string said;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::string*>(user)->append(d.message).append("\n"); }, &said);
    s::register_declared<Twice>("Twice", 1, true, &describe_twice, "sea");
    const bool first = said.empty();
    s::register_declared<Twice>("Twice", 2, true, &describe_twice, "sea", true, s::LibraryPlace::Client);
    const bool own = said.empty() && s::find_type("Twice")->version == 2 && s::find_type("Twice")->place == s::LibraryPlace::Client;
    s::register_declared<Twice>("Twice", 3, true, &describe_twice, "lake");
    s::register_declared<Twice>("Health", 9, true, &describe_twice, "lake");
    jage::test::install_sink();
    std::printf("%s", said.c_str());
    JAGE_CHECK(first && own);
    JAGE_CHECK(said.find("type Twice refused: the module sea declares it, and the module lake declares it again") != said.npos);
    JAGE_CHECK(said.find("type Health refused: the engine or a game's code declares it, and the module lake declares it again") != said.npos);
    JAGE_CHECK(s::find_type("Twice")->version == 2 && s::find_type("Twice")->module == "sea" && s::find_type("Health")->version == 2);
}

struct Placed {
    s::Vec3d ecef{6378137.0, 0, 0};
    s::Quatd rotation{};
    float scale = 1;
};
JAGE_COMPONENT(Placed, 1) { JAGE_FIELD(ecef).ecef().doc("ECEF metres"); JAGE_FIELD(rotation); JAGE_FIELD(scale).min(0); }

struct Wide64 { std::uint64_t id = 0, ranged = 0; std::int64_t count = 0; };
JAGE_COMPONENT(Wide64, 1) { JAGE_FIELD(id); JAGE_FIELD(ranged).min(0); JAGE_FIELD(count).max(9007199254740992.0); }

JAGE_TEST(json, a_u64_reads_its_digits_and_64_bit_ranges_compare_exactly) {
    // the literal above 2^63 parsed as a double and saturated; ranges compared through doubles
    const s::Type& t = *s::find_type("Wide64");
    j::Value v;
    j::ParseError e;
    std::vector<s::Issue> issues;
    Wide64 back;
    JAGE_CHECK(j::parse(R"({"id": 18364758544493064721, "ranged": -81985529216486895})", v, e));
    const bool read = s::from_json(t, v, &back, issues);
    std::printf("U64 18364758544493064721 reads %llx, its written form under min 0 %s\n", static_cast<unsigned long long>(back.id), read ? "reads" : "is refused");
    JAGE_CHECK(read && back.id == 0xfedcba9876543211u && back.ranged == 0xfedcba9876543211u);
    JAGE_CHECK(j::parse(R"({"count": 9007199254740993})", v, e));
    JAGE_CHECK(!s::from_json(t, v, &back, issues));
    JAGE_CHECK(j::parse(R"({"count": 9007199254740992})", v, e) && s::from_json(t, v, &back, issues) && back.count == 9007199254740992);
    back.id = UINT64_MAX;
    back.ranged = 0xfedcba9876543211u;
    Wide64 again;
    j::Value text;
    JAGE_CHECK(j::parse(j::write(s::to_json(t, &back)), text, e) && s::from_json(t, text, &again, issues) && again.id == UINT64_MAX && again.ranged == 0xfedcba9876543211u);
    JAGE_CHECK(j::parse(R"({"u": 18364758544493064721})", text, e) && j::write(text).find("18364758544493064721") != std::string::npos && text.find("u")->as_int() == INT64_MAX);
}

// A list whose entry 0 is another field (MeshRenderer.materials[0] is material).
struct Slots { s::AssetRef<MeshTag> first{}; s::Buffer<s::AssetRef<MeshTag>, 4> all{}; };
JAGE_COMPONENT(Slots, 1) { JAGE_FIELD(first); JAGE_FIELD(all).first_is("first"); }

JAGE_TEST(json, a_first_is_list_reads_and_writes_its_entry_0_as_the_field) {
    const s::Type& t = *s::find_type("Slots");
    JAGE_CHECK(t.fields[1].first_is_field == 0);
    // a document whose entry 0 drifted reads as the field; an empty list stays empty
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(R"({"first": "5", "all": ["9", "6"]})", v, e));
    Slots back;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::from_json(t, v, &back, issues) && back.all.size() == 2 && back.all[0].id == 5 && back.all[1].id == 6);
    JAGE_CHECK(j::parse(R"({"first": "5", "all": []})", v, e) && s::from_json(t, v, &back, issues) && back.all.size() == 0);
    // memory whose entry 0 drifted (a direct write) writes the field there
    Slots mem;
    mem.first.id = 3;
    mem.all.push_back({8});
    mem.all.push_back({4});
    const j::Value out = s::to_json(t, &mem);
    JAGE_CHECK(j::write(*out.find("all")) == j::write(j::Value(j::Array{j::Value(std::string("3")), j::Value(std::string("4"))})));
}

// A not_saved mark on one side of a first_is pair would give the pair two owners at a restore (manual 33).
struct MarkedSlots { s::AssetRef<MeshTag> first{}; s::Buffer<s::AssetRef<MeshTag>, 4> all{}; };
JAGE_COMPONENT(MarkedSlots, 1) { JAGE_FIELD(first); JAGE_FIELD(all).first_is("first"); }

JAGE_TEST(declare, a_not_saved_mark_on_one_side_of_a_first_is_pair_is_refused) {
    const s::Type& t = *s::find_type("MarkedSlots");
    JAGE_CHECK(t.fields[1].first_is_field == 0 && !t.fields[0].not_saved && !t.fields[1].not_saved);
    for (std::size_t side = 0; side < 2; ++side) {
        s::Type one = *s::find_type("MarkedSlots");
        one.fields[side].not_saved = true;
        jage::core::ThreadErrorScope errors;
        s::register_type(std::move(one));
        const std::string expected = std::string("MarkedSlots.") + (side == 0 ? "first" : "all") + ": not_saved on one side of the first_is pair";
        JAGE_CHECK(errors.errors() == 1 && errors.first_error().find(expected) != std::string_view::npos);
        JAGE_CHECK(!s::find_type("MarkedSlots")->fields[0].not_saved && !s::find_type("MarkedSlots")->fields[1].not_saved);
    }
    s::Type both = *s::find_type("MarkedSlots");
    both.fields[0].not_saved = true;
    both.fields[1].not_saved = true;
    {
        jage::core::ThreadErrorScope errors;
        s::register_type(std::move(both));
        JAGE_CHECK(errors.errors() == 0);
    }
    JAGE_CHECK(s::find_type("MarkedSlots")->fields[0].not_saved && s::find_type("MarkedSlots")->fields[1].not_saved);
}

JAGE_TEST(json, double_kinds_round_trip_bit_for_bit) {
    const s::Type& t = *s::find_type("Placed");
    JAGE_CHECK(t.fields[0].kind == s::Kind::Vec3d && t.fields[0].size == 24 && t.fields[0].ecef);
    JAGE_CHECK(t.fields[1].kind == s::Kind::Quatd && t.fields[1].size == 32 && !t.fields[1].ecef);
    JAGE_CHECK(s::kind_name(s::Kind::Vec3d) == "vec3d" && s::kind_name(s::Kind::Quatd) == "quatd");
    Placed p;
    p.ecef = {3816209.6004566797, 3737108.5475497, 3485109.5701349159};  // values a float cannot hold
    p.rotation = {0.1, -0.2, 0.30000000000000004, 0.9273618495495703};
    const std::string text = j::write(s::to_json(t, &p));
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    Placed back;
    back.ecef = {};
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::from_json(t, v, &back, issues) && issues.empty());
    JAGE_CHECK(back.ecef.x == p.ecef.x && back.ecef.y == p.ecef.y && back.ecef.z == p.ecef.z);
    JAGE_CHECK(back.rotation.z == p.rotation.z && back.rotation.w == p.rotation.w);
    JAGE_CHECK(j::parse("{\"ecef\": [1, 2], \"rotation\": [0, 0, 0, 1, 5]}", v, e));
    issues.clear();
    JAGE_CHECK(!s::from_json(t, v, &back, issues) && issues.size() == 2 && issues[0].field == "ecef" && issues[1].field == "rotation");
    std::string cs;
    s::docs_csharp(cs);
    JAGE_CHECK(cs.find("[FieldOffset(0)] [Jage.Ecef] public Jage.Vec3d ecef;") != std::string::npos);
    JAGE_CHECK(cs.find("[FieldOffset(24)] public Jage.Quatd rotation;") != std::string::npos);
    JAGE_CHECK(cs.find("[FieldOffset(56)] [Jage.Min(0)] public float scale;") != std::string::npos);  // a lower bound alone
    std::string md;
    s::docs_components(md);
    JAGE_CHECK(md.find("| ecef | vec3d |") != std::string::npos && md.find("| ECEF  | ECEF metres |") != std::string::npos);
}

// Bug: a field shown for two values ("team=Red|Blue") wrote a bar into its docs row, which split the table row in two cells
struct TeamShown { Team team = Team::Red; float reach = 1; };
JAGE_COMPONENT(TeamShown, 1) { JAGE_FIELD(team); JAGE_FIELD(reach).shown_when("team=Red|Blue"); }
JAGE_TEST(json, a_field_shown_for_several_values_keeps_its_docs_row_whole) {
    std::string md;
    s::docs_components(md);
    const std::size_t at = md.find("| reach |");
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    const std::string row = md.substr(at, md.find('\n', at) - at);
    std::printf("    %s\n", row.c_str());
    JAGE_CHECK(std::count(row.begin(), row.end(), '|') == 7 && row.find("shown when team is Red or Blue") != std::string::npos);
}

// --- systems -------------------------------------------------------------------------------------

struct Mover { s::Vec3 position{}; s::Vec3 velocity{}; };
JAGE_COMPONENT(Mover, 1) { JAGE_FIELD(position); JAGE_FIELD(velocity); }
JAGE_SYSTEM("test-move", "schematest") {
    s.group(s::SystemGroup::LateSimulation).hz(20).phase(3).order(-5);
    s.reads<Mover, Health>().writes<Mover>().reads<Mover>().doc("moves the movers");
}
JAGE_SYSTEM("test-hidden", "schematest") { s.internal(); s.writes<Health>(); }

// Bug: a union registered, and only the load of a baked chunk that held it was refused.
JAGE_TEST(declare, a_type_two_of_whose_fields_share_bytes_is_refused_with_both) {
    struct Reach {
        std::int32_t tag = 0;
        union {
            float metres = 0;
            std::uint16_t cells[2];
        };
    };
    const auto reach = [](std::string_view name) {
        return s::declare<Reach>(name, 1, true, false, [](s::Builder<Reach>& b) { b.internal(); JAGE_FIELD(cells); JAGE_FIELD(tag); JAGE_FIELD(metres); }, {});
    };
    {
        jage::core::ThreadErrorScope errors;
        JAGE_CHECK(!s::register_type(reach("SharedBytesProbe")) && s::find_type("SharedBytesProbe") == nullptr);
        JAGE_CHECK(errors.errors() == 1 && errors.first_error().find("type SharedBytesProbe refused: its fields cells and metres share bytes") != std::string_view::npos);
    }
    s::Type beside = reach("BesideBytesProbe");
    beside.fields.pop_back();
    JAGE_CHECK(s::register_type(std::move(beside)) && s::find_type("BesideBytesProbe") != nullptr);
}

JAGE_TEST(declare, system_registry_holds_name_hash_group_rate_and_access) {
    const s::SystemType* m = s::find_system("test-move");
    JAGE_CHECK(m != nullptr && m->hash == jage::core::fnv1a64("test-move") && s::find_system(m->hash) == m && &s::declared_system("test-move") == m);
    JAGE_CHECK(m->subsystem == "schematest" && m->group == s::SystemGroup::LateSimulation && m->hz == 20 && m->phase == 3 && m->order == -5 && m->doc == "moves the movers");
    JAGE_CHECK(m->reads.size() == 2 && m->reads[0] == jage::core::fnv1a64("Mover") && m->reads[1] == jage::core::fnv1a64("Health"));  // a type named twice counts once
    JAGE_CHECK(m->writes.size() == 1 && m->writes[0] == jage::core::fnv1a64("Mover"));
    JAGE_CHECK(s::find_system("test-hidden")->internal && s::find_system("not-declared") == nullptr);
    JAGE_CHECK(s::system_group_name(s::SystemGroup::Presentation) == "presentation");
}

static void describe_owner_a(s::SystemBuilder& b) { b.doc("first").hz(10); }
static void describe_owner_b(s::SystemBuilder& b) { b.doc("second"); }
static void describe_owner_a_again(s::SystemBuilder& b) { b.doc("reloaded"); }

JAGE_TEST(declare, a_system_name_belongs_to_one_module_and_only_that_module_replaces_it) {
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    s::register_system("owned-system", "a", &describe_owner_a, "module-a");
    s::register_system("owned-system", "b", &describe_owner_b, "module-b");  // another module: refused, the first stays
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
    JAGE_CHECK(s::find_system("owned-system")->module == "module-a" && s::find_system("owned-system")->doc == "first");
    s::register_system("owned-system", "a", &describe_owner_a_again, "module-a");  // the same module again is a hot reload
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1 && s::find_system("owned-system")->doc == "reloaded");
    s::SystemType script;
    script.name = "owned-system";
    script.module = "unit";
    std::string why;
    JAGE_CHECK(!s::declare_system(std::move(script), why) && why.find("module module-a") != std::string::npos);
    s::SystemType engine;
    engine.name = "owned-system";
    JAGE_CHECK(!s::declare_system(std::move(engine), why));  // a script system names its unit
    s::SystemType mine;
    mine.name = "unit-system";
    mine.module = "unit";
    JAGE_CHECK(s::declare_system(std::move(mine), why) && s::find_system("unit-system")->script);
    s::undeclare_system("unit-system", "other-unit");  // another unit's name: nothing happens
    JAGE_CHECK(s::find_system("unit-system") != nullptr);
    s::undeclare_system("unit-system", "unit");
    JAGE_CHECK(s::find_system("unit-system") == nullptr);
}

struct ModuleBuoy {
    float depth = 0;
};
static void describe_module_buoy(s::Builder<ModuleBuoy>& b) { b.field("depth", &ModuleBuoy::depth); }
struct ModuleSluice {
    float level = 0;
};
static void describe_module_sluice(s::Builder<ModuleSluice>& b) { b.field("level", &ModuleSluice::level); }

JAGE_TEST(declare, the_csharp_of_one_module_holds_its_types_and_systems_alone) {
    s::register_declared<ModuleBuoy>("ModuleBuoy", 1, true, &describe_module_buoy, "tide-lab");
    s::register_declared<ModuleSluice>("ModuleSluice", 1, true, &describe_module_sluice, "tide-lab", false, s::LibraryPlace::Server);
    s::register_system("tide-lab.rise", "tide", &describe_owner_a, "tide-lab");
    std::string cs, none, all;
    JAGE_CHECK(s::csharp_module("tide-lab", cs) && !s::csharp_module("no-lab", none) && none.empty() && !s::csharp_module("", none));
    JAGE_CHECK(cs.find("public partial struct ModuleBuoy : Jage.IComponent") != std::string::npos && cs.find("public static class TideLabDeclared") != std::string::npos);
    JAGE_CHECK(cs.find("TideLabRise = new(\"tide-lab.rise\"") != std::string::npos && cs.find("struct Mover") == std::string::npos && cs.find("struct Vec3") == std::string::npos && cs.find("test-move") == std::string::npos);
    // the client has no type of a server library: only another layout refuses the game
    JAGE_CHECK(cs.find("if (!Jage.Schema<ModuleBuoy>.LayoutMatches) return") != std::string::npos);
    JAGE_CHECK(cs.find("if (Jage.Schema<ModuleSluice>.IsDeclared && !Jage.Schema<ModuleSluice>.LayoutMatches) return") != std::string::npos);
    s::docs_csharp(all);
    const std::size_t from = cs.find("    /// <summary>The ModuleBuoy component"), to = cs.find("    }\n\n", from);
    JAGE_CHECK(from != std::string::npos && all.find(cs.substr(from, to - from)) != std::string::npos);
}

JAGE_TEST(declare, system_docs_and_csharp_list_declared_systems_and_skip_fixtures) {
    std::string md;
    s::docs_systems(md);
    JAGE_CHECK(md.find("| test-move | schematest | late-simulation | 20 Hz | 3 | -5 | Mover, Health | Mover | `0x") != std::string::npos);
    JAGE_CHECK(md.find("| moves the movers |") != std::string::npos && md.find("test-hidden") == std::string::npos);
    std::string cs;
    s::docs_csharp(cs);
    JAGE_CHECK(cs.find("public static readonly Jage.DeclaredSystem TestMove = new(\"test-move\", 0x") != std::string::npos);
    JAGE_CHECK(cs.find("\"schematest\", Jage.SystemGroup.LateSimulation, 20, 3, -5, new ulong[] { 0x") != std::string::npos);
    JAGE_CHECK(cs.find("public static readonly Jage.DeclaredSystem[] All =") != std::string::npos && cs.find("TestHidden") == std::string::npos);
}

// --- quantisation --------------------------------------------------------------------------------

struct Moving { s::Vec3 position{}; float yaw = 0; std::int32_t score = 0; double clock = 0; };
JAGE_COMPONENT(Moving, 1) {
    JAGE_FIELD(position).range(-500, 500).replicated().quantize(16, -500, 500);
    JAGE_FIELD(yaw).replicated().quantize_to(0.1, 0, 360).doc("heading in degrees");
    JAGE_FIELD(score).replicated().quantize(12, 0, 4000);
    JAGE_FIELD(clock);
}

JAGE_TEST(declare, quantisation_hints_reach_the_registry_the_docs_and_the_csharp_attributes) {
    const s::Type& t = *s::find_type("Moving");
    JAGE_CHECK(t.fields[0].quant.bits == 16 && t.fields[0].quant.min == -500 && t.fields[0].quant.max == 500);
    JAGE_CHECK(t.fields[0].quant.precision > 0.01525 && t.fields[0].quant.precision < 0.01527);  // 1000 / 65535
    JAGE_CHECK(t.fields[1].quant.bits == 12 && t.fields[1].quant.precision <= 0.1);              // the fewest bits whose step is 0.1 or finer over 0 to 360
    JAGE_CHECK(t.fields[2].quant.bits == 12 && !t.fields[3].quant.active());
    std::string md;
    s::docs_components(md);
    JAGE_CHECK(md.find("quantised 16 bits over -500 to 500, precision 0.015259 |") != std::string::npos);
    JAGE_CHECK(md.find("| yaw | f32 | `0.0` | quantised 12 bits over 0 to 360, precision 0.0879121 | replicated  | heading in degrees |") != std::string::npos);
    std::string cs;
    s::docs_csharp(cs);
    JAGE_CHECK(cs.find("[Jage.Range(-500, 500)] [Jage.Quantized(16, -500, 500)] public Jage.Vec3 position;") != std::string::npos);
    JAGE_CHECK(cs.find("[Jage.Quantized(12, 0, 360)] public float yaw;") != std::string::npos);
}

struct HeldList { float first = 0; std::vector<float> numbers; };
JAGE_STRUCT(HeldList, 1) { JAGE_FIELD(first); JAGE_FIELD(numbers); }

JAGE_TEST(declare, a_library_compares_no_layout_that_follows_the_platforms_pointers) {
    std::string cs;
    s::docs_csharp(cs);
    const std::size_t at = cs.find("class SurfaceLayouts");
    JAGE_CHECK(at != std::string::npos);
    const std::string compared = at != std::string::npos ? cs.substr(at) : std::string();
    JAGE_CHECK(cs.find("struct HeldList") != std::string::npos);
    JAGE_CHECK(compared.find("HeldList") == std::string::npos);
    JAGE_CHECK(compared.find("FineSteps") != std::string::npos && compared.find("HashContainer") != std::string::npos);
}

struct FineSteps { double phase = 0; float gain = 0; };
JAGE_COMPONENT(FineSteps, 1) {
    JAGE_FIELD(phase).replicated().quantize_step(1.0 / 65536);
    JAGE_FIELD(gain).range(1e-7, 1234.5678901234567);
}

JAGE_TEST(declare, csharp_attributes_carry_every_bit_of_their_numbers) {
    // %f printed 1/65536 as 0.000015 (1.7 percent off) and 1e-7 as 0.000000
    std::string cs;
    s::docs_csharp(cs);
    JAGE_CHECK(cs.find("[Jage.Quantized(0.0000152587890625)] public double phase;") != std::string::npos);
    JAGE_CHECK(cs.find("[Jage.Range(1e-07, 1234.5678901234567)] public float gain;") != std::string::npos);
}

struct Faulty { std::int32_t a = 0; float b = 0; bool c = false; float d = 0, e = 0, f = 0; double h = 0, i = 0; float g = 0; double j = 0; };
static void describe_faulty(s::Builder<Faulty>& b) {
    JAGE_FIELD(a).replicated().quantize(40, 0, 100);   // 40 bits do not fit an int32
    JAGE_FIELD(b).quantize(8, 0, 10);                  // not replicated
    JAGE_FIELD(c).replicated().quantize(1, 0, 1);      // a bool has no range
    JAGE_FIELD(d).replicated().quantize(8, 5, 5);      // an empty range
    JAGE_FIELD(e).replicated().quantize(0, 0, 1);      // no bits
    JAGE_FIELD(f).replicated().quantize_to(-1, 0, 1);  // no precision
    JAGE_FIELD(h).replicated().quantize(63, 0, 1);     // a bounded lane's top integer is exact up to 62 bits
    JAGE_FIELD(i).replicated().quantize_to(1e-30, 0, 1);  // no width up to 62 bits holds the precision
    JAGE_FIELD(g).replicated().quantize(8, 0, 1);      // the good hints
    JAGE_FIELD(j).replicated().quantize(62, 0, 1);
}

JAGE_TEST(validate, quantisation_hints_that_cannot_hold_are_reported_and_dropped) {
    const std::uint64_t before = jage::core::diagnostic_counts().error;
    s::register_declared<Faulty>("Faulty", 1, true, &describe_faulty);
    const std::uint64_t errors = jage::core::diagnostic_counts().error - before;
    std::printf("faulty quantisation hints: %llu errors\n", static_cast<unsigned long long>(errors));
    JAGE_CHECK(errors == 8);
    const s::Type& t = *s::find_type("Faulty");
    for (std::size_t i = 0; i < 8; ++i) JAGE_CHECK(!t.fields[i].quant.active());
    JAGE_CHECK(t.fields[8].quant.bits == 8 && t.fields[9].quant.bits == 62);
}

struct Wrapping { std::int32_t turns = 0; float local = 0; float nan = 0; float yaw = 0; s::Vec3 spin{}; s::Buffer<float> samples; };
static void describe_wrapping(s::Builder<Wrapping>& b) {
    JAGE_FIELD(turns).replicated().period(360);
    JAGE_FIELD(local).period(360);
    JAGE_FIELD(nan).replicated().period(std::numeric_limits<double>::quiet_NaN());
    JAGE_FIELD(yaw).replicated().period(360);
    JAGE_FIELD(spin).replicated().period(360);
    JAGE_FIELD(samples).replicated().period(360);
}
// A nested struct that marks no field replicated is sent whole, so its periods apply.
struct WrapPose { float yaw = 0; };
static void describe_wrap_pose(s::Builder<WrapPose>& b) { JAGE_FIELD(yaw).period(360); }

JAGE_TEST(validate, a_period_on_an_integer_an_unreplicated_field_or_not_above_zero_is_reported_and_dropped) {
    const std::uint64_t before = jage::core::diagnostic_counts().error;
    s::register_declared<Wrapping>("Wrapping", 1, true, &describe_wrapping);
    const std::uint64_t errors = jage::core::diagnostic_counts().error - before;
    std::printf("faulty periods: %llu errors\n", static_cast<unsigned long long>(errors));
    JAGE_CHECK(errors == 4);
    const s::Type& t = *s::find_type("Wrapping");
    JAGE_CHECK(t.fields[0].period == 0 && t.fields[1].period == 0 && t.fields[2].period == 0 && t.fields[5].period == 0);
    JAGE_CHECK(t.fields[3].period == 360 && t.fields[4].period == 360);
    const std::uint64_t nested_before = jage::core::diagnostic_counts().error;
    s::register_declared<WrapPose>("WrapPose", 1, false, &describe_wrap_pose);
    std::string cs;
    s::docs_csharp(cs);
    const std::size_t at = cs.find("public partial struct WrapPose : Jage.ISchemaType");
    const std::string own = at != std::string::npos ? cs.substr(at, cs.find("public partial struct", at + 1) - at) : std::string();
    std::printf("unmarked nested struct: %llu errors, period %g\n", static_cast<unsigned long long>(jage::core::diagnostic_counts().error - nested_before), s::find_type("WrapPose")->fields[0].period);
    JAGE_CHECK(jage::core::diagnostic_counts().error == nested_before && s::find_type("WrapPose")->fields[0].period == 360);
    JAGE_CHECK(own.find("[FieldOffset(0)] [Jage.Period(360)] public float yaw;") != std::string::npos);
}

// Inspector attributes (manual 14): a valid item passes, each misuse is one Error at registration naming the item
struct AttrRow { float hp = 1; };
JAGE_STRUCT(AttrRow, 1) { JAGE_FIELD(hp); }
struct Attributed { bool ranged = false; float reach = 1; float speed = 2; s::Buffer<AttrRow> rows; float plain = 0; };
static void describe_attributed(s::Builder<Attributed>& b) {
    b.inspector("button=Reset|Reset all|group:Stats,tab:Tabs/Main;window=Tools/Attributed");
    JAGE_FIELD(ranged).inspector("tab=Tabs/Main;group=Stats;order=-1");
    JAGE_FIELD(reach).inspector("show_if=ranged;info=Metres of reach");
    JAGE_FIELD(speed).inspector("hide_if=nothing;tab=Tabs;order=x;fold=Out");
    JAGE_FIELD(rows).inspector("table;enable_if=IsLoaded()");
    JAGE_FIELD(plain).inspector("table;title=");
}
JAGE_TEST(validate, inspector_attributes_parse_and_each_misuse_is_an_error_at_registration) {
    const std::vector<s::InspectorItem> items = s::inspector_items("tab=Tabs/Main;;table;show_if=mode=A|B");
    JAGE_CHECK(items.size() == 3 && items[0].key == "tab" && items[0].value == "Tabs/Main" && items[1].key == "table" && items[1].value.empty());
    JAGE_CHECK(items.size() == 3 && items[2].key == "show_if" && items[2].value == "mode=A|B");
    const std::uint64_t before = jage::core::diagnostic_counts().error;
    s::register_declared<Attributed>("Attributed", 1, true, &describe_attributed);
    const std::uint64_t errors = jage::core::diagnostic_counts().error - before;
    std::printf("misused attributes: %llu errors\n", static_cast<unsigned long long>(errors));
    // speed: hide_if names no field, tab without a page, order not a number, an unknown key; plain: table on a float, title without text
    JAGE_CHECK(errors == 6);
    const s::Type& t = *s::find_type("Attributed");
    JAGE_CHECK(t.inspector == "button=Reset|Reset all|group:Stats,tab:Tabs/Main;window=Tools/Attributed");
    for (const s::InspectorItem& item : s::inspector_items(t.inspector)) JAGE_CHECK(s::inspector_item_issue(t, nullptr, item).empty());
    for (const s::InspectorItem& item : s::inspector_items(t.fields[3].inspector)) JAGE_CHECK(s::inspector_item_issue(t, &t.fields[3], item).empty());
    JAGE_CHECK(!s::inspector_item_issue(t, &t.fields[2], s::InspectorItem{"fold", "Out"}).empty());
    std::string md;
    s::docs_components(md);
    const std::size_t at = md.find("| reach |");
    const std::string row = at != std::string::npos ? md.substr(at, md.find('\n', at) - at) : std::string();
    std::printf("    %s\n", row.c_str());
    JAGE_CHECK(std::count(row.begin(), row.end(), '|') == 7 && row.find("inspector show_if ranged, info Metres of reach") != std::string::npos);
    JAGE_CHECK(md.find("Inspector: button Reset or Reset all or group:Stats,tab:Tabs/Main, window Tools/Attributed.") != std::string::npos);
}

JAGE_TEST(validate, a_value_outside_the_quantisation_range_is_a_warning_and_kept) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse("{\"position\": [1, 2, 600], \"yaw\": 400, \"score\": 100}", v, e));
    Moving m;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::from_json(*s::find_type("Moving"), v, &m, issues));
    JAGE_CHECK(issues.size() == 2 && !issues[0].error && issues[0].field == "position" && !issues[1].error && issues[1].field == "yaw");
    JAGE_CHECK(issues[1].message.find("clamped when replicated") != std::string::npos && m.position.z == 600 && m.yaw == 400);
}

// --- localised kinds -----------------------------------------------------------------------------

struct IconTag { static constexpr std::string_view name = "texture"; };
struct Banner { s::LocalizedString title{}; s::LocalizedAsset<IconTag> icon{}; s::Buffer<s::LocalizedString> lines{}; };
JAGE_COMPONENT(Banner, 2) { JAGE_FIELD(title); JAGE_FIELD(icon); JAGE_FIELD(lines); }
JAGE_MIGRATION(Banner, 1)(j::Value& v) {
    if (auto* caption = v.find("caption")) { v.set("title", j::Value("banner." + caption->as_string())); v.erase("caption"); }
}

JAGE_TEST(json, localised_kinds_round_trip_as_term_keys) {
    const s::Type& t = *s::find_type("Banner");
    JAGE_CHECK(t.fields[0].kind == s::Kind::LocalizedString && t.fields[0].size == 8 && t.fields[1].kind == s::Kind::LocalizedAsset && t.fields[1].type == jage::core::fnv1a64("texture"));
    JAGE_CHECK(t.fields[2].kind == s::Kind::Buffer && t.fields[2].element == s::Kind::LocalizedString);
    JAGE_CHECK(s::kind_name(s::Kind::LocalizedString) == "localizedString" && s::kind_name(s::Kind::LocalizedAsset) == "localizedAsset");
    Banner b;
    b.title = s::localized("menu.start");
    b.icon.term = s::intern("icons.logo").hash;
    b.lines = {s::localized("a.one"), s::localized("a.two")};
    const std::string text = j::write(s::to_json(t, &b));
    JAGE_CHECK(text.find("\"title\": \"menu.start\"") != std::string::npos && text.find("\"icon\": \"icons.logo\"") != std::string::npos && text.find("\"a.two\"") != std::string::npos);
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    Banner back;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::from_json(t, v, &back, issues) && issues.empty());
    JAGE_CHECK(back.title == b.title && back.icon.term == b.icon.term && back.lines.size() == 2 && s::term_text(back.lines[1]) == "a.two");
    const Banner unset;
    JAGE_CHECK(j::write(s::to_json(t, &unset)).find("\"title\": \"\"") != std::string::npos && s::localized("").empty());
}

JAGE_TEST(migrate, a_literal_caption_becomes_a_term_key_in_the_next_version) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse("{\"caption\": \"start\"}", v, e));
    Banner b;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::from_json(*s::find_type("Banner"), v, &b, issues) && issues.empty());
    JAGE_CHECK(s::term_text(b.title) == "banner.start");
}

JAGE_TEST(validate, a_term_key_that_cannot_be_stored_fails_its_field) {
    const s::Type& t = *s::find_type("Banner");
    const char* bad[] = {"{\"$v\": 2, \"title\": 5}", "{\"$v\": 2, \"title\": \" lead\"}", "{\"$v\": 2, \"icon\": \"tab\\tkey\"}", "{\"$v\": 2, \"lines\": [\"ok\", \"trail \"]}"};
    for (const char* text : bad) {
        j::Value v;
        j::ParseError e;
        JAGE_CHECK(j::parse(text, v, e));
        Banner b;
        std::vector<s::Issue> issues;
        JAGE_CHECK(!s::from_json(t, v, &b, issues) && issues.size() == 1 && issues[0].type == "Banner");
    }
    // a key whose 64-bit hash belongs to other text is an Issue, never another key's text
    JAGE_CHECK(s::intern_under(jage::core::fnv1a64("collide.key"), "other.text"));
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse("{\"$v\": 2, \"title\": \"collide.key\", \"lines\": [\"collide.key\"]}", v, e));
    Banner b;
    std::vector<s::Issue> issues;
    JAGE_CHECK(!s::from_json(t, v, &b, issues) && issues.size() == 2 && issues[0].field == "title" && issues[1].field == "lines[0]");
    JAGE_CHECK(b.title.empty() && b.lines.size() == 1 && b.lines[0].empty() && issues[0].message.find("64-bit hash") != std::string::npos);
    s::StringId id;
    JAGE_CHECK(!s::try_intern("collide.key", id) && id.empty() && s::try_intern("collide.fine", id) && !id.empty());
    // a batch enters whole or not at all, under one lock
    const auto hashed = [](std::string_view text) { return s::HashedText{jage::core::fnv1a64(text), text}; };
    const s::HashedText refused[] = {hashed("batch.first"), hashed("collide.key")}, taken[] = {hashed("batch.first"), hashed("batch.second"), hashed("collide.fine")};
    JAGE_CHECK(s::intern_texts(refused) == &refused[1] && s::intern_text(s::StringId{refused[0].hash}).empty());
    const std::uint64_t locks = s::intern_locks();
    JAGE_CHECK(s::intern_texts(taken) == nullptr && s::intern_locks() == locks + 1);
    JAGE_CHECK(s::intern_text(s::StringId{taken[0].hash}) == "batch.first" && s::intern_text(s::StringId{taken[1].hash}) == "batch.second");
}

JAGE_TEST(declare, csharp_maps_term_keys_to_value_structs) {
    std::string cs;
    s::docs_csharp(cs);
    JAGE_CHECK(cs.find("public partial struct LocalizedString { public ulong term; }") != std::string::npos && cs.find("public partial struct LocalizedAsset { public ulong term; }") != std::string::npos);
    JAGE_CHECK(cs.find("public Jage.LocalizedString title;") != std::string::npos && cs.find("public Jage.LocalizedAsset icon;") != std::string::npos);
    JAGE_CHECK(cs.find("public Jage.DynamicBuffer<Jage.LocalizedString> lines;") != std::string::npos);
}

// --- events --------------------------------------------------------------------------------------

struct Hit { s::EntityRef target{}; float damage = 0; s::LocalizedString cause{}; };
JAGE_EVENT(Hit, 2) {
    b.route(s::EventRoute::ServerToClients);
    b.doc("a hit landed");
    JAGE_FIELD(target);
    JAGE_FIELD(damage).range(0, 1000).doc("hit points removed");
    JAGE_FIELD(cause);
}
JAGE_MIGRATION(Hit, 1)(j::Value& v) {
    if (auto* old = v.find("dmg")) { v.set("damage", *old); v.erase("dmg"); }
}

JAGE_TEST(declare, only_a_client_to_server_event_keeps_an_admission_mark) {
    const s::Type original = *s::find_type("Hit");
    s::Type to_clients = original;
    to_clients.admission = true;
    {
        jage::core::ThreadErrorScope errors;
        s::register_type(std::move(to_clients));
        JAGE_CHECK(errors.errors() == 1 && errors.first_error().find("Hit: only a client-to-server event passes an open admission") != std::string_view::npos);
    }
    JAGE_CHECK(!s::find_type("Hit")->admission);
    s::Type component = *s::find_type("MarkedSlots");
    component.admission = true;
    {
        jage::core::ThreadErrorScope errors;
        s::register_type(std::move(component));
        JAGE_CHECK(errors.errors() == 1 && errors.first_error().find("MarkedSlots: only a client-to-server event") != std::string_view::npos);
    }
    JAGE_CHECK(!s::find_type("MarkedSlots")->admission);
    s::Type to_server = original;
    to_server.route = s::EventRoute::ClientToServer;
    to_server.admission = true;
    {
        jage::core::ThreadErrorScope errors;
        s::register_type(std::move(to_server));
        JAGE_CHECK(errors.errors() == 0);
    }
    JAGE_CHECK(s::find_type("Hit")->admission);
    s::register_type(s::Type(original));
    JAGE_CHECK(!s::find_type("Hit")->admission && s::find_type("Hit")->route == s::EventRoute::ServerToClients);
}

JAGE_TEST(declare, events_register_with_route_version_and_fields_and_read_like_structs) {
    const s::Type* h = s::find_type("Hit");
    JAGE_CHECK(h != nullptr && h->is_event && !h->is_component && h->version == 2 && h->route == s::EventRoute::ServerToClients && h->doc == "a hit landed" && h->fields.size() == 3);
    JAGE_CHECK(s::event_route_name(s::EventRoute::ClientToServer) == "client-to-server" && s::event_route_name(s::EventRoute::Local) == "local");
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse("{\"dmg\": 9, \"cause\": \"fall\"}", v, e));  // a version 1 payload
    Hit hit;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::from_json(*h, v, &hit, issues) && issues.empty() && hit.damage == 9 && s::term_text(hit.cause) == "fall");
    issues.clear();
    hit.damage = 5000;
    JAGE_CHECK(!s::validate(*h, &hit, issues) && issues.size() == 1 && issues[0].field == "damage");
}

JAGE_TEST(declare, event_docs_and_csharp_keep_events_apart_from_components) {
    std::string events, components;
    s::docs_events(events);
    s::docs_components(components);
    JAGE_CHECK(events.find("## Hit\n\nVersion 2, 24 bytes, route server-to-clients.\n\na hit landed\n") != std::string::npos);
    JAGE_CHECK(events.find("| damage | f32 | `0.0` | min 0 max 1000  |  | hit points removed |") != std::string::npos);
    JAGE_CHECK(events.find("## Health") == std::string::npos && components.find("## Hit") == std::string::npos);
    std::string cs;
    s::docs_csharp(cs);
    JAGE_CHECK(cs.find(", Event = true, Route = Jage.EventRoute.ServerToClients)]") != std::string::npos);
    JAGE_CHECK(cs.find("public partial struct Hit : Jage.IEvent") != std::string::npos);
}

// --- profiler zones and layout facts -------------------------------------------------------------

JAGE_TEST(json, zones_cover_to_json_from_json_migration_and_validation) {
    jage::core::reset();
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse("{\"hitpoints\": 40}", v, e));  // a version 1 file: the ladder runs one migration
    Health h;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::from_json(*s::find_type("Health"), v, &h, issues));
    (void)s::to_json(*s::find_type("Health"), &h);
    JAGE_CHECK(s::validate(*s::find_type("Health"), &h, issues));
    int seen[4] = {};
    const char* names[] = {"schema.from_json", "schema.migrate", "schema.to_json", "schema.validate"};
    for (const auto profile_snapshot = jage::core::capture(); const jage::core::Zone& z : profile_snapshot.zones)
        for (int i = 0; i < 4; ++i)
            if (z.name == names[i] && z.subsystem == "schema") ++seen[i];
    JAGE_CHECK(seen[0] >= 1 && seen[1] == 1 && seen[2] >= 1 && seen[3] == 1);
}

JAGE_TEST(declare, layout_facts_of_the_value_kinds_and_the_registered_layout) {
    JAGE_CHECK(sizeof(s::Vec2) == 8 && sizeof(s::Vec3) == 12 && sizeof(s::Vec4) == 16 && sizeof(s::Quat) == 16 && sizeof(s::Color) == 16);
    JAGE_CHECK(sizeof(s::StringId) == 8 && sizeof(s::LocalizedString) == 8 && sizeof(s::LocalizedAsset<IconTag>) == 8 && sizeof(s::EntityRef) == 8 && sizeof(s::AssetRef<MeshTag>) == 8);
    JAGE_CHECK(sizeof(s::Vec3d) == 24 && sizeof(s::Quatd) == 32 && alignof(s::Vec3d) == 8 && alignof(s::Quatd) == 8 && alignof(s::Vec3) == 4 && alignof(s::StringId) == 8);
    // a buffer: the 16-byte header (the C# DynamicBuffer<T>), then 128 bytes of inline elements rounded down to whole elements
    JAGE_CHECK(sizeof(s::Buffer<float>) == 16 + 128 && s::Buffer<float>::inline_capacity == 32 && sizeof(s::Buffer<Socket>) == 16 + 5 * 24 && sizeof(s::Buffer<float, 4>) == 32);
    const s::Type& r = *s::find_type("Rig");  // vec3 at 0, quat at 12 (4-aligned), entity ref at 32 and asset ref at 40 (8-aligned), float[3] at 48, buffers at 64 and 200
    JAGE_CHECK(r.size == 344 && r.align == 8 && r.fields[0].offset == 0 && r.fields[1].offset == 12 && r.fields[2].offset == 32 && r.fields[3].offset == 40);
    JAGE_CHECK(r.fields[4].offset == 48 && r.fields[5].offset == 64 && r.fields[6].offset == 200 && r.fields[5].inline_capacity == 5 && r.fields[6].inline_capacity == 32);
    JAGE_CHECK(!r.trivial && r.relocatable && s::find_type("Health")->relocatable);
}

// --- text without the tree ------------------------------------------------------------------------

struct Versioned { std::int32_t a = 1; };
JAGE_STRUCT(Versioned, 3) { JAGE_FIELD(a); }

struct EveryKind {
    bool on = true;
    std::int8_t i8 = -8;
    std::int16_t i16 = -1600;
    std::uint8_t u8 = 200;
    std::uint16_t u16 = 60000;
    std::uint32_t u32 = 4000000000u;
    double f64 = -2.5e-300;
    float whole = 3;
    float nan = std::numeric_limits<float>::quiet_NaN();
    s::Vec2 v2{0.1f, -0.0f};
    s::Vec4 v4{1, 2, 3, 4};
    s::Color color{};
    Team team = Team::Blue;
    Team odd = static_cast<Team>(7);
    s::StringId text{};
    Versioned nested{};
    Versioned pair[2]{};
    std::int32_t scratch = 5;
};
JAGE_COMPONENT(EveryKind, 2) {
    JAGE_FIELD(on); JAGE_FIELD(i8); JAGE_FIELD(i16); JAGE_FIELD(u8); JAGE_FIELD(u16); JAGE_FIELD(u32); JAGE_FIELD(f64); JAGE_FIELD(whole); JAGE_FIELD(nan);
    JAGE_FIELD(v2); JAGE_FIELD(v4); JAGE_FIELD(color); JAGE_FIELD(team); JAGE_FIELD(odd); JAGE_FIELD(text); JAGE_FIELD(nested); JAGE_FIELD(pair); JAGE_FIELD(scratch).not_saved();
}

namespace {
std::string tree_text(const j::Value& v) {
    std::string out = j::write_line(v);
    out.pop_back();
    return out;
}
std::string direct_text(const s::Type& t, const void* data, const s::TextOptions& o = {}) {
    std::string out;
    s::append_json(out, t, data, s::default_ref_codec(), o);
    return out;
}
}  // namespace

// append_json writes the text write_line gives for to_json's tree, byte for byte: every registered type at its defaults, and
// instances holding every kind, escapes, NaN, an unknown enum value, nested versions, buffers and a first_is list.
JAGE_TEST(json, append_json_writes_the_trees_text_for_every_type_and_every_kind) {
    std::size_t types = 0, differ = 0;
    for (const s::Type* t : s::types()) {
        if (t->size == 0 || t->defaults == nullptr || !t->enum_entries.empty()) continue;
        ++types;
        if (direct_text(*t, t->defaults) != tree_text(s::to_json(*t, t->defaults))) {
            ++differ;
            std::printf("differs: %s\n", std::string(t->name).c_str());
        }
    }
    std::printf("%zu registered types at their defaults, %zu differ\n", types, differ);
    JAGE_CHECK(types > 10 && differ == 0);
    EveryKind k;
    k.text = s::intern("say \"hi\"\\\n\t\x01" "end");
    k.nested.a = -7;
    k.pair[1].a = 9;
    Rig rig;
    rig.position = {1, 2, 3};
    rig.parent.id = 42;
    rig.mesh.id = 7;
    rig.sockets.push_back(Socket{{0, 1, 0}, s::intern("hand")});
    rig.ids = {5, 6};
    Wide64 wide;
    wide.id = UINT64_MAX;
    wide.count = INT64_MIN;
    Slots slots;
    slots.first.id = 3;
    slots.all.push_back({8});
    slots.all.push_back({4});
    Banner banner;
    banner.title = s::localized("menu.start");
    banner.lines = {s::localized("a.one")};
    const std::pair<const char*, const void*> filled[] = {{"EveryKind", &k}, {"Rig", &rig}, {"Wide64", &wide}, {"Slots", &slots}, {"Banner", &banner}};
    for (const auto& [name, data] : filled) {
        const s::Type& t = *s::find_type(name);
        const std::string tree = tree_text(s::to_json(t, data)), direct = direct_text(t, data);
        if (direct != tree) std::printf("%s\n  tree   %s\n  direct %s\n", name, tree.c_str(), direct.c_str());
        JAGE_CHECK(direct == tree);
    }
    const s::Type& every = *s::find_type("EveryKind");
    j::Value saved = s::to_json(every, &k);
    saved.erase("$v");
    saved.erase("scratch");
    JAGE_CHECK(direct_text(every, &k, s::TextOptions{.saved = true, .fixed_text_strings = false}) == tree_text(saved));
    JAGE_CHECK(direct_text(every, &k).find(R"("text":"say \"hi\"\\\n\t\u0001end")") != std::string::npos);
}

// A u64 is written as its unsigned digits by both writers (the tree and append_json), and both forms read back: the digits, and an
// older record's negative int64 of the same bits.
JAGE_TEST(json, a_u64_is_written_as_unsigned_digits_and_its_older_negative_form_reads_back) {
    const s::Type& t = *s::find_type("Wide64");
    const std::uint64_t values[] = {0, static_cast<std::uint64_t>(INT64_MAX), static_cast<std::uint64_t>(INT64_MAX) + 1, UINT64_MAX};
    for (const std::uint64_t value : values) {
        Wide64 w;
        w.id = value;
        w.ranged = value;
        const std::string tree = tree_text(s::to_json(t, &w)), direct = direct_text(t, &w);
        const std::string digits = std::to_string(value);
        j::Value parsed;
        j::ParseError e;
        std::vector<s::Issue> issues;
        Wide64 back;
        const bool read = j::parse(direct, parsed, e) && s::from_json(t, parsed, &back, issues);
        std::printf("%s: tree %s, direct the same %d, read back %d\n", digits.c_str(), tree.c_str(), tree == direct ? 1 : 0, read && back.id == value && back.ranged == value ? 1 : 0);
        JAGE_CHECK(tree == direct && tree.find("\"id\":" + digits) != std::string::npos && tree.find('-') == std::string::npos);
        JAGE_CHECK(read && back.id == value && back.ranged == value);
        // the form records written before held: the int64 of the bits
        const std::string old = "{\"id\": " + std::to_string(static_cast<std::int64_t>(value)) + ", \"ranged\": " + std::to_string(static_cast<std::int64_t>(value)) + "}";
        Wide64 older;
        JAGE_CHECK(j::parse(old, parsed, e) && s::from_json(t, parsed, &older, issues) && older.id == value && older.ranged == value);
    }
}

JAGE_TEST(declare, second_registration_keeps_storage_when_unchanged_and_retires_old_fields_when_changed) {
    struct ReregProbe { float a = 3.0f; std::int32_t b = 1; };
    const auto make_probe = [](double max_a) {
        s::Type t = s::declare<ReregProbe>("ReregProbe", 1, true, false, [](s::Builder<ReregProbe>& b) {
            b.internal();
            JAGE_FIELD(a).replicated().range(0, 10);
            JAGE_FIELD(b).replicated();
        }, {});
        t.fields[0].max = max_a;
        return t;
    };
    s::register_type(make_probe(10.0));
    const s::Type* t1 = s::find_type("ReregProbe");
    JAGE_CHECK(t1 != nullptr && t1->fields.size() == 2);
    const s::Field* f1 = t1->fields.data();
    const void* def1 = t1->defaults;
    const std::uint64_t type_rev1 = t1->revision;
    const std::uint64_t global_rev1 = s::registration_revision();

    // identical second registration is a no-op keeping storage and revision
    s::register_type(make_probe(10.0));
    const s::Type* t2 = s::find_type("ReregProbe");
    JAGE_CHECK(t2 == t1 && t2->fields.data() == f1 && t2->defaults == def1);
    JAGE_CHECK(t2->revision == type_rev1 && s::registration_revision() == global_rev1);

    // changed second registration replaces fields, bumps revisions, and keeps the retired field pointer readable
    s::register_type(make_probe(25.0));
    const s::Type* t3 = s::find_type("ReregProbe");
    JAGE_CHECK(t3 == t1 && t3->fields.data() != f1 && t3->fields[0].max == 25.0);
    JAGE_CHECK(t3->revision > type_rev1 && s::registration_revision() > global_rev1);
    JAGE_CHECK(f1->name == "a" && f1->max == 10.0);
    JAGE_CHECK(s::retired_generation_count(t3->hash) == 1);
}

JAGE_TEST(declare, safe_point_queues_in_frame_and_worker_registrations_and_bounds_retired_storage) {
    struct SafePointProbe { float x = 1.0f; std::int32_t y = 2; };
    const auto make_probe = [](double max_x) {
        s::Type t = s::declare<SafePointProbe>("SafePointProbe", 1, true, false, [](s::Builder<SafePointProbe>& b) {
            b.internal();
            JAGE_FIELD(x).replicated().range(0, 10);
            JAGE_FIELD(y).replicated();
        }, {});
        t.fields[0].max = max_x;
        return t;
    };
    // a short-lived thread entering FrameScope before any simulation steps must not claim schema ownership
    std::thread loader_like([] {
        const s::FrameScope scope;
        JAGE_CHECK(s::in_frame());
    });
    loader_like.join();
    s::record_owner_thread();

    s::register_type(make_probe(10.0));
    const s::Type* t = s::find_type("SafePointProbe");
    JAGE_CHECK(t != nullptr && t->revision == 1 && s::pending_registration_count() == 0);
    const std::uint64_t hash = t->hash;

    // inside a frame: identical stays a no-op, changed queues until the safe point
    {
        const s::FrameScope scope;
        JAGE_CHECK(s::in_frame());
        s::register_type(make_probe(10.0));
        JAGE_CHECK(s::pending_registration_count() == 0);
        s::register_type(make_probe(42.0));
        JAGE_CHECK(s::pending_registration_count() == 1 && s::has_pending_registration(hash));
        JAGE_CHECK(t->fields[0].max == 10.0 && t->revision == 1);
        JAGE_CHECK(s::apply_pending_registrations() == 0);  // refused inside a frame
    }
    JAGE_CHECK(!s::in_frame());
    JAGE_CHECK(s::apply_pending_registrations() == 1);
    JAGE_CHECK(s::pending_registration_count() == 0 && t->fields[0].max == 42.0 && t->revision == 2);

    // worker thread: changed registration queues and applies at the safe point on the main thread
    s::set_worker_thread(true);
    s::register_type(make_probe(77.0));
    JAGE_CHECK(s::pending_registration_count() == 1 && t->fields[0].max == 42.0);
    s::set_worker_thread(false);

    // applying queued registrations off the simulation owner thread emits an Error and refuses
    struct ErrorCapture {
        std::atomic<int> errors{0};
        std::string last;
    } cap;
    void* prev_user = nullptr;
    auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<ErrorCapture*>(u);
        if (d.severity == jage::core::Severity::Error && d.subsystem == "schema") {
            c->errors.fetch_add(1, std::memory_order_relaxed);
            c->last = std::string(d.message);
        }
    }, &cap);
    std::size_t other_applied = 99;
    std::thread off_owner([&] { other_applied = s::apply_pending_registrations(); });
    off_owner.join();
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    JAGE_CHECK(other_applied == 0 && cap.errors.load() == 1 && cap.last.find("owner thread") != std::string::npos);
    JAGE_CHECK(s::pending_registration_count() == 1 && t->fields[0].max == 42.0);

    JAGE_CHECK(s::apply_pending_registrations() == 1);
    JAGE_CHECK(t->fields[0].max == 77.0 && t->revision == 3);

    // 1,000 changed re-registrations keep retired storage bounded to at most one generation per type
    const std::size_t retired_before = s::retired_generation_count();
    const s::Field* prev_field = nullptr;
    for (int i = 0; i < 1000; ++i) {
        prev_field = t->fields.data();
        s::register_type(make_probe(100.0 + static_cast<double>(i)));
        JAGE_CHECK(s::retired_generation_count(hash) == 1);
    }
    JAGE_CHECK(t->revision == 1003 && t->fields[0].max == 1099.0);
    JAGE_CHECK(prev_field != nullptr && prev_field->name == "x" && prev_field->max == 1098.0);
    JAGE_CHECK(s::retired_generation_count() == retired_before);
}

JAGE_TEST(declare, a_new_type_is_known_at_once_while_another_thread_holds_a_frame_and_a_changed_one_waits) {
    struct BootFleetProbe { float speed = 1.0f; };
    const auto make = [](double max_speed) {
        s::Type t = s::declare<BootFleetProbe>("BootFleetProbe", 1, true, false, [](s::Builder<BootFleetProbe>& b) {
            b.internal();
            JAGE_FIELD(speed).range(0, 10);
        }, {});
        t.fields[0].max = max_speed;
        return t;
    };
    const std::uint64_t hash = make(10.0).hash;
    s::set_owner_thread();
    std::atomic<bool> in_scope{false}, release{false}, seen_by_other{false};
    // the other thread stays inside a frame and looks the type up the whole time, as a job wait at boot does
    std::thread other([&] {
        const s::FrameScope scope;
        in_scope.store(true, std::memory_order_release);
        const jage::test::HangDeadline deadline;
        while (!release.load(std::memory_order_acquire) && deadline.open()) {
            if (s::find_type(hash) != nullptr) seen_by_other.store(true, std::memory_order_release);
            std::this_thread::yield();
        }
    });
    for (const jage::test::HangDeadline deadline; !in_scope.load(std::memory_order_acquire) && deadline.open();) std::this_thread::yield();
    JAGE_CHECK(in_scope.load(std::memory_order_acquire) && !s::in_frame());
    const std::uint64_t revision_before = s::registration_revision();
    s::register_type(make(10.0));
    const s::Type* t = s::find_type("BootFleetProbe");
    const auto table = s::types();
    const bool in_table = std::find(table.begin(), table.end(), t) != table.end();
    std::printf("a new type registered while another thread holds a frame: by name %s, by hash %s, in types() %s, %zu queued\n", t != nullptr ? "found" : "missing",
                s::find_type(hash) != nullptr ? "found" : "missing", t != nullptr && in_table ? "yes" : "no", s::pending_registration_count());
    JAGE_CHECK(t != nullptr && s::find_type(hash) == t && in_table && s::pending_registration_count() == 0);
    JAGE_CHECK(s::registration_revision() == revision_before);
    if (t != nullptr) {
        // a changed definition the owner makes in its frame waits: the other thread may hold its fields
        {
            const s::FrameScope own;
            s::register_type(make(42.0));
        }
        JAGE_CHECK(s::pending_registration_count() == 1 && t->fields[0].max == 10.0 && t->revision == 1);
        for (const jage::test::HangDeadline deadline; !seen_by_other.load(std::memory_order_acquire) && deadline.open();) std::this_thread::yield();
    }
    release.store(true, std::memory_order_release);
    other.join();
    JAGE_CHECK(seen_by_other.load(std::memory_order_acquire));
    JAGE_CHECK(!s::in_frame() && s::apply_pending_registrations() == 1);
    JAGE_CHECK(t != nullptr && t->fields[0].max == 42.0 && t->revision == 2 && s::registration_revision() > revision_before);
}

namespace {
std::vector<std::uint64_t> g_late_notices;
void record_late_notices(std::span<const std::uint64_t> changed) { g_late_notices.insert(g_late_notices.end(), changed.begin(), changed.end()); }
struct PrefixProbe { float v = 1.0f; };
s::Type prefix_probe(std::string_view name) {
    return s::declare<PrefixProbe>(name, 1, true, false, [](s::Builder<PrefixProbe>& b) {
        b.internal();
        JAGE_FIELD(v);
    }, {});
}
void wait_for(const std::atomic<int>& value, int wanted) {
    for (const jage::test::HangDeadline deadline; value.load(std::memory_order_acquire) != wanted && deadline.open();) std::this_thread::yield();
}
}  // namespace

JAGE_TEST(declare, a_new_type_registered_in_a_frame_bumps_the_revision_and_runs_the_hooks_at_the_next_safe_point) {
    struct LateNoticeProbe { float v = 1.0f; };
    s::set_owner_thread();
    s::add_safe_point_hook(&record_late_notices);
    g_late_notices.clear();
    const std::uint64_t revision_before = s::registration_revision();
    std::uint64_t hash = 0;
    {
        const s::FrameScope frame;
        s::register_declared<LateNoticeProbe>("LateNoticeProbe", 1, true, [](s::Builder<LateNoticeProbe>& b) {
            b.internal();
            JAGE_FIELD(v);
        });
        const s::Type* t = s::find_type("LateNoticeProbe");
        hash = t != nullptr ? t->hash : 0;
        JAGE_CHECK(t != nullptr && s::registration_revision() == revision_before && g_late_notices.empty());
    }
    (void)s::apply_pending_registrations();
    const auto noticed = std::count(g_late_notices.begin(), g_late_notices.end(), hash);
    std::printf("a new type registered in a frame, at the next safe point: revision %llu to %llu, the hooks named it %lld times\n", static_cast<unsigned long long>(revision_before),
                static_cast<unsigned long long>(s::registration_revision()), static_cast<long long>(noticed));
    JAGE_CHECK(hash != 0 && s::registration_revision() > revision_before && noticed == 1);
}

JAGE_TEST(declare, a_reader_in_a_frame_sees_a_prefix_of_new_types_in_order_and_types_spans_stay_readable) {
    static constexpr std::string_view kStepped[] = {"PrefixStep00", "PrefixStep01", "PrefixStep02", "PrefixStep03", "PrefixStep04", "PrefixStep05", "PrefixStep06", "PrefixStep07"};
    static constexpr std::string_view kFree[] = {"PrefixFree00", "PrefixFree01", "PrefixFree02", "PrefixFree03", "PrefixFree04", "PrefixFree05", "PrefixFree06", "PrefixFree07",
                                                 "PrefixFree08", "PrefixFree09", "PrefixFree10", "PrefixFree11", "PrefixFree12", "PrefixFree13", "PrefixFree14", "PrefixFree15"};
    constexpr int kSteps = static_cast<int>(std::size(kStepped));
    constexpr int kFrees = static_cast<int>(std::size(kFree));
    s::set_owner_thread();
    std::atomic<int> published{-1}, sampled{-1}, free_done{0};
    std::atomic<bool> reader_ok{true};
    std::atomic<int> prefix_breaks{0}, types_reads{0};
    const auto complete = [](const s::Type* t, std::string_view name) {
        return t->name == name && t->hash == jage::core::fnv1a64(name) && t->fields.size() == 1 && t->fields[0].name == "v" && t->revision == 1;
    };
    std::thread reader([&] {
        const s::FrameScope frame;
        const std::span<const s::Type* const> before = s::types();
        const std::vector<const s::Type*> before_copy(before.begin(), before.end());
        // stepped: the registering thread waits for each sample, so the state seen is constructed
        for (int k = 0; k <= kSteps; ++k) {
            wait_for(published, k);
            int found = 0;
            for (int i = 0; i < kSteps; ++i) {
                const s::Type* t = s::find_type(kStepped[i]);
                if (t == nullptr) continue;
                ++found;
                if (i >= k || !complete(t, kStepped[i])) reader_ok.store(false, std::memory_order_relaxed);
            }
            int listed = 0;
            const std::span<const s::Type* const> now = s::types();
            for (std::size_t i = 0; i < now.size(); ++i) {
                if (now[i]->name.starts_with("PrefixStep")) ++listed;
                if (i > 0 && now[i - 1]->name >= now[i]->name) reader_ok.store(false, std::memory_order_relaxed);
            }
            if (found != k || listed != k) reader_ok.store(false, std::memory_order_relaxed);
            sampled.store(k, std::memory_order_release);
        }
        // free-running: whatever moment it samples, a later entry found means every earlier one is found and complete
        bool all = false;
        for (const jage::test::HangDeadline deadline; !all && deadline.open();) {
            bool later_found = false;
            for (int i = kFrees - 1; i >= 0; --i) {
                const s::Type* t = s::find_type(kFree[i]);
                if (t != nullptr && !complete(t, kFree[i])) reader_ok.store(false, std::memory_order_relaxed);
                if (t == nullptr && later_found) prefix_breaks.fetch_add(1, std::memory_order_relaxed);
                later_found = later_found || t != nullptr;
            }
            std::size_t names = 0;
            for (const s::Type* t : s::types()) names += t->name.size();
            if (names == 0) reader_ok.store(false, std::memory_order_relaxed);
            types_reads.fetch_add(1, std::memory_order_relaxed);
            all = free_done.load(std::memory_order_acquire) == 1 && s::find_type(kFree[kFrees - 1]) != nullptr;
        }
        // the span taken first still reads as it was: the same entries, none of the new ones
        bool same = before.size() == before_copy.size();
        for (std::size_t i = 0; same && i < before.size(); ++i) same = before[i] == before_copy[i] && !before[i]->name.starts_with("Prefix");
        if (!same) reader_ok.store(false, std::memory_order_relaxed);
    });
    for (int k = 0; k <= kSteps; ++k) {
        if (k > 0) JAGE_CHECK(s::register_type(prefix_probe(kStepped[k - 1])));
        published.store(k, std::memory_order_release);
        wait_for(sampled, k);
    }
    for (int i = 0; i < kFrees; ++i) JAGE_CHECK(s::register_type(prefix_probe(kFree[i])));
    free_done.store(1, std::memory_order_release);
    reader.join();
    std::printf("a reader in a frame: %d stepped samples, %d types() reads while %d types registered, %d prefix breaks, %s\n", kSteps + 1, types_reads.load(), kFrees,
                prefix_breaks.load(), reader_ok.load() ? "every entry complete and the first span unchanged" : "a check failed");
    JAGE_CHECK(sampled.load() == kSteps && reader_ok.load() && prefix_breaks.load() == 0 && types_reads.load() >= 1);
    JAGE_CHECK(!s::in_frame());
    (void)s::apply_pending_registrations();
}


namespace {

// Diagnostics of the test, kept as text: a severity letter, the subsystem and the message per line.
struct Captured {
    std::mutex mutex;
    std::string text;
};
class Capture {
public:
    Capture() {
        prev_ = jage::core::diagnostic_sink(&prev_user_);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* c = static_cast<Captured*>(u);
            const char* sev = d.severity == jage::core::Severity::Error ? "E " : d.severity == jage::core::Severity::Warning ? "W " : "I ";
            const std::lock_guard lock(c->mutex);
            c->text += sev + std::string(d.subsystem) + ": " + std::string(d.message) + "\n";
        }, &captured_);
    }
    ~Capture() { jage::core::replace_diagnostic_sink(prev_, prev_user_); }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    std::string text() {
        const std::lock_guard lock(captured_.mutex);
        return captured_.text;
    }
    std::size_t count(std::string_view what) {
        const std::string t = text();
        std::size_t n = 0;
        for (std::size_t at = t.find(what); at != std::string::npos; at = t.find(what, at + 1)) ++n;
        return n;
    }

private:
    Captured captured_;
    void* prev_user_ = nullptr;
    decltype(jage::core::diagnostic_sink(nullptr)) prev_{};
};

struct GateProbe { float v = 0.0f; };
s::Type gate_type(std::string_view name, double max, const float* defaults = nullptr) {
    s::Type t = s::declare<GateProbe>(name, 1, true, false, [](s::Builder<GateProbe>& b) {
        b.internal();
        JAGE_FIELD(v).range(0, 1);
    }, {});
    t.fields[0].max = max;
    if (defaults != nullptr) {
        t.defaults = defaults;
        t.defaults_owner.reset();
    }
    return t;
}
template <typename Cond> bool wait_until(const Cond& cond) {
    for (const jage::test::HangDeadline deadline; !cond() && deadline.open();) std::this_thread::yield();
    return cond();
}
// A short bound for the tests that run into it; the default comes back at the end of the scope.
struct ShortBound {
    ShortBound() { s::set_drain_bound_for_tests(20'000'000); }
    ~ShortBound() { s::set_drain_bound_for_tests(0); }
    ShortBound(const ShortBound&) = delete;
    ShortBound& operator=(const ShortBound&) = delete;
};
// A thread that holds a read scope until released.
class Holder {
public:
    explicit Holder(const char* label) : thread_([this, label] {
        const s::ReadScope scope(label);
        open_.store(true, std::memory_order_release);
        (void)wait_until([this] { return release_.load(std::memory_order_acquire); });
    }) { (void)wait_until([this] { return open_.load(std::memory_order_acquire); }); }
    ~Holder() { release(); }
    Holder(const Holder&) = delete;
    Holder& operator=(const Holder&) = delete;
    void release() {
        release_.store(true, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }

private:
    std::atomic<bool> open_{false}, release_{false};
    std::thread thread_;
};

}  // namespace

// Option 1: a lookup reads only the name and the hash, which an applied change never writes.
JAGE_TEST(gate, a_lookup_outside_a_scope_reads_only_keys_that_never_change) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(gate_type("OutsideProbe", 1.0)));
    const std::uint64_t hash = jage::core::fnv1a64("OutsideProbe");
    Capture capture;  // the read check cannot tell a reader of keys only: it names this thread once
    constexpr int kApplies = 64;
    std::atomic<int> applies{0}, reads{0};
    std::atomic<bool> lookups_ok{true};
    // in no scope: it never holds the owner back; relaxed counters, so only the registry orders the two threads
    std::thread reader([&] {
        for (const jage::test::HangDeadline deadline; applies.load(std::memory_order_relaxed) < kApplies && deadline.open();) {
            const s::Type* by_name = s::find_type("OutsideProbe");
            const s::Type* by_hash = s::find_type(hash);
            std::size_t names = 0;
            for (const s::Type* t : s::types()) names += t->name.size();
            if (by_name == nullptr || by_name != by_hash || by_name->hash != hash || by_name->name != "OutsideProbe" || names == 0) lookups_ok.store(false, std::memory_order_relaxed);
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });
    for (int i = 1; i <= kApplies; ++i) {
        const int seen = reads.load(std::memory_order_relaxed);
        (void)wait_until([&] { return reads.load(std::memory_order_relaxed) != seen; });
        {
            const s::FrameScope frame;
            JAGE_CHECK(s::register_type(gate_type("OutsideProbe", 1.0 + i)));
        }
        JAGE_CHECK(s::apply_pending_registrations() == 1);
        applies.store(i, std::memory_order_relaxed);
    }
    reader.join();
    const s::Type* t = s::find_type("OutsideProbe");
    std::printf("a reader in no scope: %d lookups across %d applied changes; the last max %.0f, revision %llu\n", reads.load(), applies.load(), t != nullptr ? t->fields[0].max : -1.0,
                t != nullptr ? static_cast<unsigned long long>(t->revision) : 0ull);
    JAGE_CHECK(lookups_ok.load() && t != nullptr && t->fields[0].max == 1.0 + kApplies);
    JAGE_CHECK(capture.count("read OutsideProbe outside a read scope") == 1 && capture.count("E ") == 1);
}

// Option 5: a reader in a scope sees a definition whole, old or new; the owner's change waits for its scope.
JAGE_TEST(gate, a_reader_in_a_scope_sees_a_whole_old_or_a_whole_new_definition) {
    s::set_owner_thread();
    static std::deque<float> defaults;
    defaults.push_back(1.0f);
    JAGE_CHECK(s::register_type(gate_type("WholeProbe", 1.0, &defaults.back())));
    constexpr int kChanges = 64;
    std::atomic<int> changes{0}, samples{0}, torn{0};
    std::thread reader([&] {
        for (const jage::test::HangDeadline deadline; changes.load(std::memory_order_relaxed) < kChanges && deadline.open();) {
            const s::ReadScope scope("test-reader");
            const s::Type* t = s::find_type("WholeProbe");
            const double revision = static_cast<double>(t->revision);
            if (t->fields.size() != 1 || t->fields[0].max != revision || *static_cast<const float*>(t->defaults) != static_cast<float>(revision)) torn.fetch_add(1, std::memory_order_relaxed);
            samples.fetch_add(1, std::memory_order_relaxed);
        }
    });
    Capture capture;
    for (int i = 1; i <= kChanges; ++i) {
        const int seen = samples.load(std::memory_order_relaxed);
        (void)wait_until([&] { return samples.load(std::memory_order_relaxed) != seen; });
        const double next = static_cast<double>(s::find_type("WholeProbe")->revision + 1);
        defaults.push_back(static_cast<float>(next));
        JAGE_CHECK(s::register_type(gate_type("WholeProbe", next, &defaults.back())));
        changes.store(i, std::memory_order_relaxed);
    }
    reader.join();
    std::printf("a reader in a scope: %d samples across %d changes, %d torn; diagnostics: %s\n", samples.load(), changes.load(), torn.load(), capture.text().empty() ? "none" : capture.text().c_str());
    JAGE_CHECK(torn.load() == 0 && s::find_type("WholeProbe")->revision == 1 + kChanges && capture.text().empty());
}

// Option 1: the registry keeps its own copy of a name and refuses a hash that is not fnv1a64 of it.
JAGE_TEST(gate, a_type_keeps_its_own_name_and_a_wrong_hash_is_refused) {
    s::set_owner_thread();
    std::string name = "OwnedNameProbe";
    JAGE_CHECK(s::register_type(gate_type(name, 1.0)));
    const s::Type* t = s::find_type("OwnedNameProbe");
    const char* kept = t != nullptr ? t->name.data() : nullptr;
    name.assign("XXXXXXXXXXXXXX");
    std::string again = "OwnedNameProbe";
    JAGE_CHECK(s::register_type(gate_type(again, 2.0)));
    JAGE_CHECK(t != nullptr && kept != name.data() && kept != again.data() && t->name.data() == kept && t->name == "OwnedNameProbe" && t->fields[0].max == 2.0);
    Capture capture;
    s::Type wrong = gate_type("WrongHashProbe", 1.0);
    wrong.hash = 42;
    JAGE_CHECK(!s::register_type(std::move(wrong)) && s::find_type("WrongHashProbe") == nullptr);
    JAGE_CHECK(capture.count("E schema: type WrongHashProbe refused: its hash is not fnv1a64 of its name") == 1);
}

// A declare<T> default instance has an owner at every stage: the live count of each probe is bounded, with no sanitizer.
template <int Tag> struct CountedProbe {
    static inline int live = 0;
    float x = 1.0f;
    CountedProbe() { ++live; }
    CountedProbe(const CountedProbe& o) : x(o.x) { ++live; }
    CountedProbe& operator=(const CountedProbe&) = default;
    ~CountedProbe() { --live; }
};
template <int Tag> s::Type counted_type(std::string_view name, double max) {
    s::Type t = s::declare<CountedProbe<Tag>>(name, 1, false, false, [](s::Builder<CountedProbe<Tag>>& b) {
        b.internal();
        JAGE_FIELD(x).range(0, 10);
    }, {});
    t.fields[0].max = max;
    return t;
}

JAGE_TEST(declare, an_unchanged_re_registration_frees_its_default_instance) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(counted_type<0>("CountedSameProbe", 1.0)));
    JAGE_CHECK(CountedProbe<0>::live == 1);
    for (int i = 0; i < 8; ++i) JAGE_CHECK(s::register_type(counted_type<0>("CountedSameProbe", 1.0)));
    std::printf("unchanged re-registrations: %d live default instances after 8, 1 allowed\n", CountedProbe<0>::live);
    JAGE_CHECK(CountedProbe<0>::live == 1);
}

JAGE_TEST(declare, a_changed_re_registration_keeps_the_registered_and_one_retired_default_instance) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(counted_type<1>("CountedChangedProbe", 1.0)));
    const s::Type* t = s::find_type("CountedChangedProbe");
    for (int i = 0; i < 8; ++i) JAGE_CHECK(s::register_type(counted_type<1>("CountedChangedProbe", 2.0 + i)));
    std::printf("changed re-registrations: %d live default instances after 8, 2 allowed\n", CountedProbe<1>::live);
    JAGE_CHECK(CountedProbe<1>::live == 2 && t != nullptr && t->revision == 9 && s::retired_generation_count(t->hash) == 1);
    // a copy of the registered definition shares its instance: registering it changed frees nothing the registry reads
    s::Type copy = *t;
    copy.fields[0].max = 99.0;
    JAGE_CHECK(s::register_type(std::move(copy)) && s::register_type(counted_type<1>("CountedChangedProbe", 3.0)));
    JAGE_CHECK(CountedProbe<1>::live == 2 && static_cast<const CountedProbe<1>*>(t->defaults)->x == 1.0f);
}

JAGE_TEST(declare, a_queued_change_replaced_or_dropped_frees_its_default_instance) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(counted_type<2>("CountedQueuedProbe", 1.0)));
    {
        const s::FrameScope scope;
        for (int i = 0; i < 8; ++i) JAGE_CHECK(s::register_type(counted_type<2>("CountedQueuedProbe", 2.0 + i)));
        std::printf("queued changes: %d live default instances after 8, 2 allowed\n", CountedProbe<2>::live);
        JAGE_CHECK(CountedProbe<2>::live == 2 && s::pending_registration_count() == 1);
        JAGE_CHECK(s::register_type(counted_type<2>("CountedQueuedProbe", 1.0)));
        JAGE_CHECK(CountedProbe<2>::live == 1 && s::pending_registration_count() == 0);
        JAGE_CHECK(s::register_type(counted_type<2>("CountedQueuedProbe", 5.0)));
    }
    JAGE_CHECK(s::apply_pending_registrations() == 1 && CountedProbe<2>::live == 2);
}

JAGE_TEST(declare, a_refused_registration_frees_its_default_instance) {
    s::set_owner_thread();
    Capture capture;
    {
        s::Type wrong = counted_type<3>("CountedRefusedProbe", 1.0);
        wrong.hash = 42;
        JAGE_CHECK(CountedProbe<3>::live == 1 && !s::register_type(std::move(wrong)));
    }
    std::printf("a refused registration: %d live default instances, 0 allowed\n", CountedProbe<3>::live);
    JAGE_CHECK(CountedProbe<3>::live == 0 && capture.count("E schema: type CountedRefusedProbe refused") == 1);
}

// The registry keeps its own copy of every text of a definition: a declaring module's storage may go away once the type is registered.
s::Type texts_type(std::string_view module, std::string_view doc, std::string_view field, std::string_view field_doc, double max) {
    s::Type t = gate_type("OwnedTextsProbe", max);
    t.module = module;
    t.doc = doc;
    t.fields[0].name = field;
    t.fields[0].doc = field_doc;
    return t;
}
JAGE_TEST(gate, a_type_keeps_its_own_module_doc_and_field_and_entry_names) {
    s::set_owner_thread();
    for (const double max : {1.0, 2.0}) {  // a new type, then a changed definition
        auto module = std::make_unique<std::string>("texts-module-" + std::to_string(static_cast<int>(max)));
        auto doc = std::make_unique<std::string>("a type whose texts lived on the heap");
        auto field = std::make_unique<std::string>("value_on_the_heap");
        auto field_doc = std::make_unique<std::string>("its field's doc on the heap");
        JAGE_CHECK(s::register_type(texts_type(*module, *doc, *field, *field_doc, max)));
        module.reset();
        doc.reset();
        field.reset();
        field_doc.reset();
        const s::Type* t = s::find_type("OwnedTextsProbe");
        JAGE_CHECK(t != nullptr && t->fields.size() == 1 && t->fields[0].max == max);
        if (t == nullptr || t->fields.size() != 1) continue;
        std::printf("kept: [%s] %s; %s: %s\n", std::string(t->module).c_str(), std::string(t->doc).c_str(), std::string(t->fields[0].name).c_str(), std::string(t->fields[0].doc).c_str());
        JAGE_CHECK(t->module == "texts-module-" + std::to_string(static_cast<int>(max)) && t->doc == "a type whose texts lived on the heap");
        JAGE_CHECK(t->fields[0].name == "value_on_the_heap" && t->fields[0].doc == "its field's doc on the heap");
    }
    auto red = std::make_unique<std::string>("HeapRed");
    s::Type e;
    e.name = "OwnedEntriesProbe";
    e.hash = jage::core::fnv1a64(e.name);
    e.internal = true;
    e.enum_entries.push_back(s::EnumEntry{*red, 0});
    JAGE_CHECK(s::register_type(std::move(e)));
    red.reset();
    const s::Type* entries = s::find_type("OwnedEntriesProbe");
    JAGE_CHECK(entries != nullptr && entries->enum_entries.size() == 1 && entries->enum_entries[0].name == "HeapRed");
}

// A changed definition queued inside the owner's frame keeps no view of the caller's strings until the safe point applies it.
JAGE_TEST(gate, a_queued_change_keeps_its_own_texts_until_the_safe_point) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(gate_type("OwnedTextsQueuedProbe", 1.0)));
    {
        const s::FrameScope frame;
        auto name = std::make_unique<std::string>("OwnedTextsQueuedProbe");
        auto module = std::make_unique<std::string>("queued-module-on-the-heap");
        auto doc = std::make_unique<std::string>("a queued doc on the heap");
        auto field = std::make_unique<std::string>("queued_value_on_the_heap");
        auto field_doc = std::make_unique<std::string>("a queued field doc on the heap");
        s::Type t = texts_type(*module, *doc, *field, *field_doc, 2.0);
        t.name = *name;
        t.hash = jage::core::fnv1a64(t.name);
        JAGE_CHECK(s::register_type(std::move(t)) && s::pending_registration_count() == 1);
        name.reset();
        module.reset();
        doc.reset();
        field.reset();
        field_doc.reset();
    }
    JAGE_CHECK(s::apply_pending_registrations() == 1);
    const s::Type* t = s::find_type("OwnedTextsQueuedProbe");
    JAGE_CHECK(t != nullptr && t->fields.size() == 1);
    if (t == nullptr || t->fields.size() != 1) return;
    std::printf("applied at the safe point: [%s] %s; %s: %s, max %.0f\n", std::string(t->module).c_str(), std::string(t->doc).c_str(), std::string(t->fields[0].name).c_str(),
                std::string(t->fields[0].doc).c_str(), t->fields[0].max);
    JAGE_CHECK(t->name == "OwnedTextsQueuedProbe" && t->module == "queued-module-on-the-heap" && t->doc == "a queued doc on the heap");
    JAGE_CHECK(t->fields[0].name == "queued_value_on_the_heap" && t->fields[0].doc == "a queued field doc on the heap" && t->fields[0].max == 2.0);
}

// A scope on the owner thread costs nothing and holds nothing back: its own change applies at once.
JAGE_TEST(gate, a_scope_on_the_owner_holds_nothing_back) {
    s::set_owner_thread();
    const ShortBound bound;
    JAGE_CHECK(s::register_type(gate_type("OwnerScopeProbe", 1.0)));
    Capture capture;
    {
        const s::ReadScope scope("owner");
        JAGE_CHECK(s::register_type(gate_type("OwnerScopeProbe", 2.0)) && s::find_type("OwnerScopeProbe")->fields[0].max == 2.0);
        {
            const s::FrameScope frame;
            JAGE_CHECK(s::register_type(gate_type("OwnerScopeProbe", 3.0)) && s::pending_registration_count() == 1);
        }
        JAGE_CHECK(s::apply_pending_registrations() == 1 && s::find_type("OwnerScopeProbe")->fields[0].max == 3.0);
    }
    JAGE_CHECK(capture.text().empty());
}

// Writer preference: once a drain began, a new reader waits for the apply and reads the new definition; a nested open passes.
JAGE_TEST(gate, a_new_reader_waits_for_a_pending_apply_and_a_nested_open_passes) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(gate_type("PreferenceProbe", 1.0)));
    std::atomic<bool> a_open{false}, nested_passed{false}, b_go{false}, b_trying{false};
    std::atomic<double> b_seen{0.0};
    std::thread b([&] {
        (void)wait_until([&] { return b_go.load(); });
        b_trying.store(true);
        const s::ReadScope scope("reader-b");
        b_seen.store(s::find_type("PreferenceProbe")->fields[0].max);
    });
    std::thread a([&] {
        const s::ReadScope scope("reader-a");
        a_open.store(true);
        (void)wait_until([] { return s::apply_pending_for_tests(); });
        {
            const s::ReadScope nested("reader-a-nested");
            nested_passed.store(true);
        }
        b_go.store(true);
        (void)wait_until([&] { return b_trying.load(); });
    });
    (void)wait_until([&] { return a_open.load(); });
    const bool applied = s::register_type(gate_type("PreferenceProbe", 99.0));
    a.join();
    b.join();
    std::printf("writer preference: the change %s, the nested open %s, the waiting reader read max %.0f\n", applied ? "applied" : "refused", nested_passed.load() ? "passed" : "waited", b_seen.load());
    JAGE_CHECK(applied && nested_passed.load() && b_seen.load() == 99.0);
}

// A change a reader holds back past the bound is refused whole, and the refusal names the reader.
JAGE_TEST(gate, a_change_held_back_past_the_bound_is_refused_and_names_the_reader) {
    s::set_owner_thread();
    const ShortBound bound;
    JAGE_CHECK(s::register_type(gate_type("BoundProbe", 1.0)));
    Capture capture;
    {
        Holder holder("test-holder");
        JAGE_CHECK(!s::register_type(gate_type("BoundProbe", 2.0)));
    }
    std::printf("refused: %s", capture.text().c_str());
    JAGE_CHECK(capture.count("E schema: the change of BoundProbe was refused: test-holder on thread") == 1);
    JAGE_CHECK(s::find_type("BoundProbe")->fields[0].max == 1.0 && s::pending_registration_count() == 0);
}

// An ordinary safe point never waits and keeps the change queued; the 600th in a row waits once, bounded, then warns.
JAGE_TEST(gate, a_safe_point_keeps_a_held_change_queued_and_waits_once_after_600) {
    s::set_owner_thread();
    const ShortBound bound;
    JAGE_CHECK(s::register_type(gate_type("SkipProbe", 1.0)));
    Capture capture;
    Holder holder("slow-reader");
    {
        const s::FrameScope frame;
        JAGE_CHECK(s::register_type(gate_type("SkipProbe", 2.0)) && s::pending_registration_count() == 1);
    }
    int warned_at = 0;
    for (int i = 1; i <= 600; ++i) {
        JAGE_CHECK(s::apply_pending_registrations() == 0);
        if (warned_at == 0 && capture.count("W schema: queued schema changes wait: slow-reader") != 0) warned_at = i;
    }
    std::printf("held back: the warning at safe point %d, %zu queued, max %.0f\n", warned_at, s::pending_registration_count(), s::find_type("SkipProbe")->fields[0].max);
    JAGE_CHECK(warned_at == 600 && capture.count("W schema:") == 1 && s::pending_registration_count() == 1 && s::find_type("SkipProbe")->fields[0].max == 1.0);
    holder.release();
    JAGE_CHECK(s::apply_pending_registrations() == 1 && s::find_type("SkipProbe")->fields[0].max == 2.0);
}

// A frame on another thread reads like a scope; the owner's own frame only queues its change.
JAGE_TEST(gate, a_frame_on_another_thread_holds_a_change_and_the_owners_frame_queues) {
    s::set_owner_thread();
    const ShortBound bound;
    JAGE_CHECK(s::register_type(gate_type("FrameGateProbe", 1.0)));
    Capture capture;
    std::atomic<bool> in_frame{false}, release{false};
    std::thread other([&] {
        const s::FrameScope frame;
        in_frame.store(true);
        (void)wait_until([&] { return release.load(); });
    });
    (void)wait_until([&] { return in_frame.load(); });
    JAGE_CHECK(!s::register_type(gate_type("FrameGateProbe", 2.0)));
    {
        const s::FrameScope own;
        JAGE_CHECK(s::register_type(gate_type("FrameGateProbe", 3.0)) && s::pending_registration_count() == 1);
    }
    release.store(true);
    other.join();
    JAGE_CHECK(capture.count("was refused: frame on thread") == 1);
    JAGE_CHECK(s::apply_pending_registrations() == 1 && s::find_type("FrameGateProbe")->fields[0].max == 3.0);
}

// A frame opened inside a read scope while the owner drains is a nested open: the drain ends, no deadlock.
JAGE_TEST(gate, a_frame_inside_a_scope_during_a_drain_does_not_deadlock) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(gate_type("NestedFrameProbe", 1.0)));
    std::atomic<bool> open{false}, framed{false};
    std::thread third([&] {
        const s::ReadScope scope("third");
        open.store(true);
        (void)wait_until([] { return s::apply_pending_for_tests(); });
        const s::FrameScope frame;
        framed.store(true);
    });
    (void)wait_until([&] { return open.load(); });
    const bool applied = s::register_type(gate_type("NestedFrameProbe", 2.0));
    third.join();
    JAGE_CHECK(applied && framed.load() && s::find_type("NestedFrameProbe")->fields[0].max == 2.0);
}

// A batch applies whole or not at all: a held-back drain and the type limit both refuse it before anything is written.
JAGE_TEST(gate, a_batch_is_refused_whole_by_a_held_drain_and_by_the_type_limit) {
    s::set_owner_thread();
    const ShortBound bound;
    JAGE_CHECK(s::register_type(gate_type("BatchA", 1.0)) && s::register_type(gate_type("BatchB", 1.0)));
    Capture capture;
    {
        const s::Type a = gate_type("BatchA", 2.0), b = gate_type("BatchB", 2.0);
        const s::Type* members[] = {&a, &b};
        Holder holder("batch-holder");
        const s::BatchScope batch(members, "test");
        JAGE_CHECK(!batch.ok() && batch.refused_by_drain() && batch.error().find("batch-holder") != std::string::npos);
    }
    JAGE_CHECK(s::find_type("BatchA")->fields[0].max == 1.0 && s::find_type("BatchB")->fields[0].max == 1.0);
    s::set_type_capacity_for_tests(s::types().size() + 1);
    {
        const s::Type c = gate_type("BatchNewC", 1.0), d = gate_type("BatchNewD", 1.0);
        const s::Type* members[] = {&c, &d};
        const s::BatchScope batch(members, "test");
        JAGE_CHECK(!batch.ok() && !batch.refused_by_drain() && batch.error().find("the schema registry is full") != std::string::npos);
    }
    s::set_type_capacity_for_tests(~std::size_t{0});
    std::printf("refused batches: %s", capture.text().c_str());
    JAGE_CHECK(s::find_type("BatchNewC") == nullptr && s::find_type("BatchNewD") == nullptr && capture.count("E schema:") == 2);
}

// The read check names a lookup in no scope once per thread, and stays silent under OwnerJoin, a job cover and no owner.
JAGE_TEST(gate, the_read_check_names_an_unscoped_lookup_and_knows_joined_and_ownerless_threads) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(gate_type("CheckProbe", 1.0)));
    Capture capture;
    std::thread([] { (void)s::find_type("CheckProbe"); (void)s::find_type("CheckProbe"); }).join();
    const std::size_t unscoped = capture.count("outside a read scope");
    std::thread([] { const s::ReadScope scope("checked"); (void)s::find_type("CheckProbe"); }).join();
    std::thread([] { s::set_job_read_cover(true); (void)s::find_type("CheckProbe"); s::set_job_read_cover(false); }).join();
    {
        const s::OwnerJoin join;
        std::thread([] { (void)s::types(); }).join();
    }
    s::forget_owner_for_tests();
    std::thread([] { (void)s::find_type("CheckProbe"); }).join();
    s::set_owner_thread();
    std::printf("read check: %zu for the unscoped thread, %zu in all\n", unscoped, capture.count("outside a read scope"));
    JAGE_CHECK(unscoped == 1 && capture.count("outside a read scope") == 1);
}

// A thread that holds a scope and becomes the owner does not wait on itself; ownership moving off an open scope is named.
JAGE_TEST(gate, a_new_owner_skips_its_own_slot_and_a_hand_over_off_an_open_scope_is_named) {
    s::set_owner_thread();
    const ShortBound bound;
    JAGE_CHECK(s::register_type(gate_type("HandOverProbe", 1.0)));
    Capture capture;
    std::atomic<bool> took{false}, give_back{false};
    bool applied = false;
    std::thread b([&] {
        const s::ReadScope scope("new-owner");
        s::set_owner_thread();
        applied = s::register_type(gate_type("HandOverProbe", 2.0));
        took.store(true);
        (void)wait_until([&] { return give_back.load(); });
    });
    (void)wait_until([&] { return took.load(); });
    s::set_owner_thread();
    give_back.store(true);
    b.join();
    std::printf("hand-over: %s", capture.text().c_str());
    JAGE_CHECK(applied && s::find_type("HandOverProbe")->fields[0].max == 2.0 && capture.count("E schema: schema ownership moved while the previous owner") == 1);
    JAGE_CHECK(capture.count("was refused") == 0);
}

// A thread gives its slot back when it ends: short-lived readers reuse slots instead of growing the list.
JAGE_TEST(gate, a_thread_gives_its_reader_slot_back_when_it_ends) {
    s::set_owner_thread();
    std::thread([] { const s::ReadScope scope("first"); }).join();
    const std::size_t before = s::reader_slots_in_use_for_tests();
    for (int i = 0; i < 40; ++i) std::thread([] { const s::ReadScope scope("short-lived"); }).join();
    std::printf("reader slots in use: %zu before, %zu after 40 threads\n", before, s::reader_slots_in_use_for_tests());
    JAGE_CHECK(s::reader_slots_in_use_for_tests() == before);
}

// The owner's own scope holds nothing back but records its depth: ownership moving off it is named too.
JAGE_TEST(gate, a_hand_over_off_the_owners_own_open_scope_is_named) {
    s::set_owner_thread();
    Capture capture;
    {
        const s::ReadScope scope("owner-reading");
        std::thread([] { s::set_owner_thread(); }).join();
    }
    s::set_owner_thread();
    std::printf("hand-over off the owner's scope: %s", capture.text().c_str());
    JAGE_CHECK(capture.count("E schema: schema ownership moved while the previous owner") == 1);
}

namespace {
// A script unit's system whose period, reads and writes all say which declaration it is.
s::SystemType gate_system(const char* name, std::uint32_t n) {
    s::SystemType t;
    t.name = name;
    t.module = "gate-unit";
    t.subsystem = "script";
    t.internal = true;
    t.hz = n;
    t.order = static_cast<std::int32_t>(n);
    for (std::uint32_t i = 0; i < n; ++i) t.reads.push_back(1000 + i);
    for (std::uint32_t i = 0; i < n; ++i) t.writes.push_back(2000 + i);
    return t;
}
bool whole_system(const s::SystemType& t) {
    if (t.reads.size() != t.hz || t.writes.size() != t.hz || t.order != static_cast<std::int32_t>(t.hz)) return false;
    for (std::uint32_t i = 0; i < t.hz; ++i)
        if (t.reads[i] != 1000 + i || t.writes[i] != 2000 + i) return false;
    return true;
}
}  // namespace

// A re-declared system is never rewritten in place under a reader: a reader in a scope sees the whole old or the whole new one,
// and the list it walks holds still while a unit adds and removes systems.
JAGE_TEST(gate, a_reader_in_a_scope_sees_a_whole_old_or_a_whole_new_system) {
    s::set_owner_thread();
    std::string why;
    JAGE_CHECK(s::declare_system(gate_system("gate-system-probe", 1), why));
    constexpr std::uint32_t kChanges = 64;
    std::atomic<std::uint32_t> changes{0};
    std::atomic<int> samples{0}, torn{0};
    std::thread reader([&] {
        for (const jage::test::HangDeadline deadline; changes.load(std::memory_order_relaxed) < kChanges && deadline.open();) {
            const s::ReadScope scope("test-reader");
            const s::SystemType* t = s::find_system("gate-system-probe");
            if (t == nullptr || !whole_system(*t)) torn.fetch_add(1, std::memory_order_relaxed);
            for (const s::SystemType* each : s::systems())
                if (each->module == "gate-unit" && !whole_system(*each)) torn.fetch_add(1, std::memory_order_relaxed);
            samples.fetch_add(1, std::memory_order_relaxed);
        }
    });
    Capture capture;
    for (std::uint32_t i = 2; i <= kChanges + 1; ++i) {
        const int seen = samples.load(std::memory_order_relaxed);
        (void)wait_until([&] { return samples.load(std::memory_order_relaxed) != seen; });
        JAGE_CHECK(s::declare_system(gate_system("gate-system-probe", i), why));
        JAGE_CHECK(s::declare_system(gate_system(i % 2 == 0 ? "gate-system-even" : "gate-system-odd", i), why));
        s::undeclare_system(i % 2 == 0 ? "gate-system-odd" : "gate-system-even", "gate-unit");
        changes.store(i - 1, std::memory_order_relaxed);
    }
    reader.join();
    std::printf("a reader of systems in a scope: %d samples across %u re-declarations, %d torn; diagnostics: %s\n", samples.load(), changes.load(), torn.load(),
                capture.text().empty() ? "none" : capture.text().c_str());
    JAGE_CHECK(torn.load() == 0 && s::find_system("gate-system-probe")->hz == kChanges + 1 && capture.text().empty());
    s::undeclare_system("gate-system-probe", "gate-unit");
    s::undeclare_system("gate-system-odd", "gate-unit");
    s::undeclare_system("gate-system-even", "gate-unit");
}

// A re-declaration a reader holds back past the bound waits, listed as before, and the next safe point with no reader open lists it.
JAGE_TEST(gate, a_system_re_declaration_held_back_waits_for_the_safe_point) {
    s::set_owner_thread();
    const ShortBound bound;
    std::string why;
    JAGE_CHECK(s::declare_system(gate_system("gate-system-held", 1), why));
    Capture capture;
    {
        Holder holder("test-holder");
        JAGE_CHECK(s::declare_system(gate_system("gate-system-held", 2), why));
        JAGE_CHECK(s::find_system("gate-system-held")->hz == 1);
        JAGE_CHECK(s::apply_pending_registrations() == 0 && s::find_system("gate-system-held")->hz == 1);  // a safe point never waits
    }
    (void)s::apply_pending_registrations();
    JAGE_CHECK(s::find_system("gate-system-held")->hz == 2 && capture.text().empty());
    {
        const s::FrameScope frame;  // inside the owner's frame a change waits for the frame's end
        JAGE_CHECK(s::declare_system(gate_system("gate-system-held", 3), why) && s::find_system("gate-system-held")->hz == 2);
    }
    (void)s::apply_pending_registrations();
    JAGE_CHECK(s::find_system("gate-system-held")->hz == 3);
    s::undeclare_system("gate-system-held", "gate-unit");
    JAGE_CHECK(s::find_system("gate-system-held") == nullptr);
}

// A unit's system changes collected in one batch are listed under one drain; while a reader holds it they all wait for a safe point.
JAGE_TEST(gate, a_system_batch_is_listed_whole_now_or_at_the_safe_point) {
    s::set_owner_thread();
    std::string why;
    JAGE_CHECK(s::declare_system(gate_system("gate-batch-kept", 1), why));
    {
        s::SystemBatch batch;
        JAGE_CHECK(s::declare_system(gate_system("gate-batch-new", 2), why) && s::declare_system(gate_system("gate-batch-kept", 3), why));
        JAGE_CHECK(s::find_system("gate-batch-new") == nullptr && s::find_system("gate-batch-kept")->hz == 1);  // collected, not listed
        JAGE_CHECK(batch.apply());
    }
    JAGE_CHECK(s::find_system("gate-batch-new")->hz == 2 && s::find_system("gate-batch-kept")->hz == 3);
    Capture capture;
    s::refuse_system_drains_for_tests(0, 1);
    {
        s::SystemBatch batch;
        s::undeclare_system("gate-batch-new", "gate-unit");
        JAGE_CHECK(s::declare_system(gate_system("gate-batch-kept", 4), why));
        JAGE_CHECK(!batch.apply());
    }
    JAGE_CHECK(s::find_system("gate-batch-new")->hz == 2 && s::find_system("gate-batch-kept")->hz == 3);  // both wait, neither alone
    (void)s::apply_pending_registrations();
    JAGE_CHECK(s::find_system("gate-batch-new") == nullptr && s::find_system("gate-batch-kept")->hz == 4 && capture.text().empty());
    s::undeclare_system("gate-batch-kept", "gate-unit");
    JAGE_CHECK(s::find_system("gate-batch-kept") == nullptr);
}

namespace {
void count_migration(jage::core::json::Value& object) {
    object = jage::core::json::Value(object.is_number() ? object.as_double() + 1.0 : 1.0);
}
}  // namespace

// A reader in a scope runs a type's migration ladder while the owner registers more migrations for it: the list it walks holds still.
JAGE_TEST(gate, a_reader_runs_a_migration_ladder_while_the_owner_adds_migrations) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(gate_type("MigrationLadderProbe", 1.0)));
    constexpr std::uint32_t kMigrations = 64;
    std::atomic<std::uint32_t> added{0};
    std::atomic<int> samples{0}, torn{0};
    std::thread reader([&] {
        for (const jage::test::HangDeadline deadline; added.load(std::memory_order_relaxed) < kMigrations && deadline.open();) {
            const s::ReadScope scope("test-reader");
            const s::Type* t = s::find_type("MigrationLadderProbe");
            jage::core::json::Value object(0.0);
            std::uint32_t expected = 0;
            for (const s::Migration& m : t->migrations) {
                if (m.from != expected++ || m.fn == nullptr) torn.fetch_add(1, std::memory_order_relaxed);
                else m.fn(object);
            }
            if (object.as_double() != static_cast<double>(t->migrations.size())) torn.fetch_add(1, std::memory_order_relaxed);
            samples.fetch_add(1, std::memory_order_relaxed);
        }
    });
    Capture capture;
    for (std::uint32_t i = 0; i < kMigrations; ++i) {
        const int seen = samples.load(std::memory_order_relaxed);
        (void)wait_until([&] { return samples.load(std::memory_order_relaxed) != seen; });
        s::register_migration("MigrationLadderProbe", i, &count_migration);
        added.store(i + 1, std::memory_order_relaxed);
    }
    reader.join();
    const std::size_t attached_while_read = s::find_type("MigrationLadderProbe")->migrations.size();
    (void)s::apply_pending_registrations();  // what the reader held back attaches at the safe point
    std::printf("a reader of migrations in a scope: %zu of %u attached while it read, the rest at the safe point\n", attached_while_read, added.load());
    std::printf("a reader of migrations in a scope: %d samples across %u added, %d torn; diagnostics: %s\n", samples.load(), added.load(), torn.load(),
                capture.text().empty() ? "none" : capture.text().c_str());
    JAGE_CHECK(torn.load() == 0 && s::find_type("MigrationLadderProbe")->migrations.size() == kMigrations && capture.text().empty());
}

namespace {
bool step_from_context(jage::core::json::Value& object, void* context) {
    object.set("v", jage::core::json::Value(*static_cast<const double*>(context)));
    return true;
}
s::Type stepped_type(std::string_view name) {
    s::Type t = gate_type(name, 1.0);
    t.version = 2;
    return t;
}
bool reads_v1(std::string_view name, float& v, std::string& issue) {
    jage::core::json::Value object = jage::core::json::Value(jage::core::json::Object{});
    object.set("$v", jage::core::json::Value(static_cast<std::int64_t>(1)));
    GateProbe p;
    std::vector<s::Issue> issues;
    const bool ok = s::from_json(*s::find_type(name), object, &p, issues);
    v = p.v;
    issue = issues.empty() ? std::string() : issues.front().message;
    return ok;
}
}  // namespace

// A step with a context runs with it; its owner's removal takes out that owner's steps only, attached or pending, and the version is free again.
JAGE_TEST(gate, an_owned_step_runs_with_its_context_and_leaves_with_its_owner_only) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(stepped_type("StepProbe")) && s::register_type(stepped_type("StepOtherProbe")));
    double mine = 0.75, other = 0.25;
    Capture capture;
    s::register_migration_step("StepProbe", 1, &step_from_context, &mine, 41);
    s::register_migration_step("StepOtherProbe", 1, &step_from_context, &other, 42);
    s::register_migration_step("StepLaterProbe", 1, &step_from_context, &mine, 41);  // pending: no such type yet
    float v = 0;
    std::string issue;
    JAGE_CHECK(reads_v1("StepProbe", v, issue) && v == 0.75f);
    JAGE_CHECK(reads_v1("StepOtherProbe", v, issue) && v == 0.25f);
    std::string error;
    JAGE_CHECK(s::remove_migrations(41, error) && error.empty());
    JAGE_CHECK(s::find_type("StepProbe")->migrations.empty() && s::find_type("StepOtherProbe")->migrations.size() == 1);
    JAGE_CHECK(!reads_v1("StepProbe", v, issue) && issue == "no migration from version 1 to 2");
    JAGE_CHECK(s::register_type(stepped_type("StepLaterProbe")) && s::find_type("StepLaterProbe")->migrations.empty());
    s::register_migration_step("StepProbe", 1, &step_from_context, &other, 41);  // the reloaded unit's step
    JAGE_CHECK(reads_v1("StepProbe", v, issue) && v == 0.25f);
    s::register_migration_step("StepProbe", 2, &step_from_context, &mine, 0);
    std::printf("owned steps: %s", capture.text().empty() ? "no diagnostics\n" : capture.text().c_str());
    JAGE_CHECK(capture.count("E schema: type StepProbe: a migration step from version 2 needs a function and an owner; refused") == 1);
    JAGE_CHECK(capture.count("E schema:") == 1);
    JAGE_CHECK(s::remove_migrations(41, error) && s::remove_migrations(42, error) && s::remove_migrations(42, error));
}

// A removal a reader holds past the bound, or one inside the owner's frame, removes nothing; outside both it removes every step of the owner.
JAGE_TEST(gate, a_step_removal_a_reader_holds_or_inside_the_frame_is_refused_whole) {
    const ShortBound bound;
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(stepped_type("StepHeldProbe")) && s::register_type(stepped_type("StepHeldOtherProbe")));
    double value = 0.5;
    s::register_migration_step("StepHeldProbe", 1, &step_from_context, &value, 51);
    s::register_migration_step("StepHeldOtherProbe", 1, &step_from_context, &value, 51);
    std::string error;
    {
        Holder holder("test-holder");
        JAGE_CHECK(!s::remove_migrations(51, error));
        std::printf("held removal: %s\n", error.c_str());
        JAGE_CHECK(error.find("test-holder") != std::string::npos && error.ends_with("; they stay"));
    }
    JAGE_CHECK(s::find_type("StepHeldProbe")->migrations.size() == 1 && s::find_type("StepHeldOtherProbe")->migrations.size() == 1);
    float v = 0;
    std::string issue;
    JAGE_CHECK(reads_v1("StepHeldProbe", v, issue) && v == 0.5f);
    {
        const s::FrameScope frame;
        error.clear();
        JAGE_CHECK(!s::remove_migrations(51, error) && error == "migration steps leave on the simulation owner thread outside its frame; they stay");
    }
    JAGE_CHECK(s::find_type("StepHeldProbe")->migrations.size() == 1);
    JAGE_CHECK(s::remove_migrations(51, error) && s::find_type("StepHeldProbe")->migrations.empty() && s::find_type("StepHeldOtherProbe")->migrations.empty());
}

// Inside the owner's frame a migration for a registered type waits for the safe point; one for a type not yet registered attaches when it is.
JAGE_TEST(gate, a_migration_inside_the_owners_frame_waits_for_the_safe_point) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(gate_type("MigrationFrameProbe", 1.0)));
    {
        const s::FrameScope frame;
        s::register_migration("MigrationFrameProbe", 0, &count_migration);
        JAGE_CHECK(s::find_type("MigrationFrameProbe")->migrations.empty() && s::apply_pending_registrations() == 0);
    }
    JAGE_CHECK(s::apply_pending_registrations() == 1 && s::find_type("MigrationFrameProbe")->migrations.size() == 1);
    s::register_migration("MigrationEarlyProbe", 0, &count_migration);
    JAGE_CHECK(s::find_type("MigrationEarlyProbe") == nullptr);
    JAGE_CHECK(s::register_type(gate_type("MigrationEarlyProbe", 1.0)) && s::find_type("MigrationEarlyProbe")->migrations.size() == 1);
    s::register_migration("MigrationEarlyProbe", 1, &count_migration);  // on the owner outside a frame: at once
    JAGE_CHECK(s::find_type("MigrationEarlyProbe")->migrations.size() == 2);
    {
        Holder holder("test-holder");  // a reader holds the gate: the owner does not wait, the migration waits for the safe point
        s::set_drain_bound_for_tests(30'000'000'000);  // a path that waited would stand here for 30 s
        const auto t0 = std::chrono::steady_clock::now();
        s::register_migration("MigrationEarlyProbe", 2, &count_migration);
        const double waited_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        s::set_drain_bound_for_tests(0);
        std::printf("held migration: the owner waited %.2f ms\n", waited_ms);
        (void)jage::test::hang_guard("register_migration under a held gate", waited_ms, 10000, "ms");
        JAGE_CHECK(s::find_type("MigrationEarlyProbe")->migrations.size() == 2);
    }
    JAGE_CHECK(s::apply_pending_registrations() == 1 && s::find_type("MigrationEarlyProbe")->migrations.size() == 3);
    Capture capture;
    s::register_migration("MigrationEarlyProbe", 1, &count_migration);
    s::register_migration("MigrationLaterProbe", 0, &count_migration);
    s::register_migration("MigrationLaterProbe", 0, &count_migration);
    std::printf("duplicates: %s", capture.text().c_str());
    JAGE_CHECK(s::find_type("MigrationEarlyProbe")->migrations.size() == 3);
    JAGE_CHECK(capture.count("E schema: type MigrationEarlyProbe: a second migration from version 1 was refused; the first registered stays") == 1);
    JAGE_CHECK(capture.count("E schema: type MigrationLaterProbe: a second migration from version 0 was refused; the first registered stays") == 1);
    JAGE_CHECK(s::register_type(gate_type("MigrationLaterProbe", 1.0)) && s::find_type("MigrationLaterProbe")->migrations.size() == 1);
}

// An abandoned step of a resident unit is replaced under the new owner through the gate with a Warning; a live duplicate is refused.
JAGE_TEST(gate, abandoned_migration_steps_are_replaced_through_the_gate_while_live_duplicates_are_refused) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(stepped_type("StepAbandonedProbe")));
    double first = 0.25, second = 0.75, third = 0.5;
    Capture capture;
    JAGE_CHECK(s::register_migration_step("StepAbandonedProbe", 1, &step_from_context, &first, 61));
    // Live duplicate: refused with an Error and false return; the first step stays.
    JAGE_CHECK(!s::register_migration_step("StepAbandonedProbe", 1, &step_from_context, &second, 62));
    float v = 0;
    std::string issue;
    JAGE_CHECK(reads_v1("StepAbandonedProbe", v, issue) && v == 0.25f);
    JAGE_CHECK(capture.count("E schema: type StepAbandonedProbe: a second migration from version 1 was refused; the first registered stays") == 1);
    // Abandon owner 61: replacement under owner 62 succeeds with a Warning naming type and version.
    s::abandon_migrations(61);
    JAGE_CHECK(s::register_migration_step("StepAbandonedProbe", 1, &step_from_context, &second, 62));
    JAGE_CHECK(s::find_type("StepAbandonedProbe")->migrations.size() == 1);
    JAGE_CHECK(reads_v1("StepAbandonedProbe", v, issue) && v == 0.75f);
    JAGE_CHECK(capture.count("W schema: type StepAbandonedProbe: replaced leftover migration from version 1 of a resident unit") == 1);
    // Abandon owner 62 while a reader holds a scope: replacement waits for the safe point without disturbing the live reader.
    s::abandon_migrations(62);
    {
        Holder holder("abandoned-reader");
        JAGE_CHECK(s::register_migration_step("StepAbandonedProbe", 1, &step_from_context, &third, 63));
        JAGE_CHECK(reads_v1("StepAbandonedProbe", v, issue) && v == 0.75f);
        JAGE_CHECK(capture.count("W schema: type StepAbandonedProbe: queued replacement of leftover migration from version 1 of a resident unit") == 1);
    }
    JAGE_CHECK(s::apply_pending_registrations() == 1);
    JAGE_CHECK(s::find_type("StepAbandonedProbe")->migrations.size() == 1);
    JAGE_CHECK(reads_v1("StepAbandonedProbe", v, issue) && v == 0.5f);
    std::string error;
    JAGE_CHECK(s::remove_migrations(63, error) && s::find_type("StepAbandonedProbe")->migrations.empty());
}

// Abandoned migration owners are reclaimed once all of their steps are replaced, and abandoning an owner without steps inserts nothing.
JAGE_TEST(gate, reclaiming_replaced_abandoned_migration_owners_bounds_abandoned_owners) {
    s::set_owner_thread();
    JAGE_CHECK(s::register_type(stepped_type("StepReclaimProbe")));
    const std::size_t base = s::abandoned_migration_owners_count();
    s::abandon_migrations(900);
    JAGE_CHECK(s::abandoned_migration_owners_count() == base);
    double v1 = 1.0, v2 = 2.0, v3 = 3.0;
    // Owner 901 holds two versions: replacing only version 1 keeps 901 abandoned until version 2 is also replaced.
    JAGE_CHECK(s::register_migration_step("StepReclaimProbe", 1, &step_from_context, &v1, 901));
    JAGE_CHECK(s::register_migration_step("StepReclaimProbe", 2, &step_from_context, &v1, 901));
    s::abandon_migrations(901);
    JAGE_CHECK(s::abandoned_migration_owners_count() == base + 1);
    JAGE_CHECK(s::register_migration_step("StepReclaimProbe", 1, &step_from_context, &v2, 902));
    JAGE_CHECK(s::abandoned_migration_owners_count() == base + 1 && s::migration_owner_referenced(901));
    JAGE_CHECK(s::register_migration_step("StepReclaimProbe", 2, &step_from_context, &v2, 902));
    std::printf("    after full replacement of 901: abandoned=%zu (base=%zu) ref901=%d\n",
                s::abandoned_migration_owners_count(), base, s::migration_owner_referenced(901) ? 1 : 0);
    JAGE_CHECK(s::abandoned_migration_owners_count() == base && !s::migration_owner_referenced(901));
    // Queued replacement under a held reader reclaims owner 902 once the safe point applies.
    s::abandon_migrations(902);
    JAGE_CHECK(s::abandoned_migration_owners_count() == base + 1);
    {
        Holder holder("reclaim-reader");
        JAGE_CHECK(s::register_migration_step("StepReclaimProbe", 1, &step_from_context, &v3, 903));
        JAGE_CHECK(s::register_migration_step("StepReclaimProbe", 2, &step_from_context, &v3, 903));
        JAGE_CHECK(s::abandoned_migration_owners_count() == base + 1 && s::migration_owner_referenced(902));
    }
    JAGE_CHECK(s::apply_pending_registrations() == 2);
    std::printf("    after safe-point replacement of 902: abandoned=%zu (base=%zu) ref902=%d\n",
                s::abandoned_migration_owners_count(), base, s::migration_owner_referenced(902) ? 1 : 0);
    JAGE_CHECK(s::abandoned_migration_owners_count() == base && !s::migration_owner_referenced(902));
    std::string error;
    JAGE_CHECK(s::remove_migrations(903, error) && s::find_type("StepReclaimProbe")->migrations.empty());
}

struct LedgerFields { std::int64_t coins = 0; float ratio = 0; std::uint32_t counts[2]{}; };
static void describe_ledger(s::Builder<LedgerFields>& b) {
    JAGE_FIELD(coins).ledger("coins");
    JAGE_FIELD(ratio).ledger("ratio");
    JAGE_FIELD(counts).ledger("counts");
}
JAGE_TEST(validate, ledgers_require_a_single_integer_component_field) {
    const auto errors = jage::core::diagnostic_counts().error;
    s::register_declared<LedgerFields>("LedgerFields", 1, true, &describe_ledger);
    const auto& fields = s::find_type("LedgerFields")->fields;
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 2);
    JAGE_CHECK(fields[0].ledger == "coins" && fields[1].ledger.empty() && fields[2].ledger.empty());
}

struct StoredStampChild { std::int32_t count = 0; };
JAGE_STRUCT(StoredStampChild, 1) { b.internal(); JAGE_FIELD(count); }
struct StoredStampParent { StoredStampChild child{}; std::int32_t value = 0; };
JAGE_COMPONENT(StoredStampParent, 1) { b.internal(); JAGE_FIELD(child); JAGE_FIELD(value); }

JAGE_TEST(json, stamp_version_stored_writes_version_one_and_preserves_older_stamps) {
    const s::Type& parent = *s::find_type("StoredStampParent");
    j::Value obj(j::Object{{"value", j::Value(7)}, {"child", j::Value(j::Object{{"count", j::Value(3)}})}});
    JAGE_CHECK(s::stamp_version(parent, obj, s::Unstamped::Stored));
    JAGE_CHECK(obj.find("$v") != nullptr && obj.find("$v")->as_int() == 1);
    const j::Value* child = obj.find("child");
    JAGE_CHECK(child != nullptr && child->find("$v") != nullptr && child->find("$v")->as_int() == 1);
    // An object naming another version leaves itself and its nested structs untouched.
    j::Value older(j::Object{{"$v", j::Value(4)}, {"child", j::Value(j::Object{{"count", j::Value(1)}})}});
    JAGE_CHECK(!s::stamp_version(parent, older, s::Unstamped::Stored));
    JAGE_CHECK(older.find("$v")->as_int() == 4 && older.find("child")->find("$v") == nullptr);
}
