#include <algorithm>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/platform/file.hpp"
#include "jage/python/generator.hpp"
#include "jage/python/layout.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace p = jage::python;
namespace s = jage::schema;

struct GenModuleThing { float speed = 2; s::Vec3d where{}; };
struct GenEngineThing { std::uint32_t count = 0; s::StringId name{}; };
struct GenBufferThing { s::Buffer<std::int32_t, 4> values; };
namespace {
void describe_module_thing(s::Builder<GenModuleThing>& b) { b.internal(); JAGE_FIELD(speed).doc("knots"); JAGE_FIELD(where); }
const s::Registration g_module_thing{[] { s::register_declared<GenModuleThing>("GenModuleThing", 1, true, &describe_module_thing, "gen-fixture"); }};
}  // namespace
JAGE_COMPONENT(GenEngineThing, 1) { b.internal(); JAGE_FIELD(count); JAGE_FIELD(name); }
JAGE_COMPONENT(GenBufferThing, 1) { b.internal(); JAGE_FIELD(values); }
enum class GenMode : std::uint8_t { Idle = 0, Run = 1 };
JAGE_ENUM(GenMode, {"Idle", 0}, {"Run", 1});
struct GenInner { float depth = 1; GenMode mode = GenMode::Idle; };
JAGE_STRUCT(GenInner, 1) { b.internal(); JAGE_FIELD(depth); JAGE_FIELD(mode); }
struct GenOuter { GenInner inner{}; std::uint32_t tally = 0; };
JAGE_COMPONENT(GenOuter, 1) { b.internal(); JAGE_FIELD(inner); JAGE_FIELD(tally); }

namespace {

std::string file(const std::vector<std::pair<std::string, std::string>>& files, std::string_view name) {
    for (const auto& [n, t] : files)
        if (n == name) return t;
    return {};
}

// The headers, the main file and every unit of the bindings, in file order.
std::string sources(const std::vector<std::pair<std::string, std::string>>& files) {
    std::string out;
    for (const auto& [n, t] : files)
        if (n.starts_with("jage_generated")) out += t;
    return out;
}

std::size_t count(const std::string& text, const std::string& what) {
    std::size_t n = 0;
    for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + what.size())) ++n;
    return n;
}

bool is_enum_type(const s::Type& t) { return t.defaults == nullptr && t.fields.empty() && !t.is_component; }

// Whether a field of `t` holds the struct (or enum) with `hash`, directly or as a buffer's element.
bool names_type(const s::Type& t, std::uint64_t hash, s::Kind kind) {
    for (const s::Field& f : t.fields)
        if (f.type == hash && (f.kind == kind || (f.kind == s::Kind::Buffer && f.element == kind))) return true;
    return false;
}

}  // namespace

namespace {
void export_fixture(p::GeneratorOutput& out) {
    out.stubs.emplace_back("__init__", "def sample() -> int: ...\n");
    out.package_exports.emplace_back("sample");
}
}  // namespace
JAGE_PYTHON_GENERATOR_EXTENSION("sample", &export_fixture);

JAGE_TEST(generator, a_module_can_export_a_root_binding_and_its_stub) {
    const auto files = p::generate_files();
    const auto init = file(files, "_jage/__init__.pyi");
    JAGE_CHECK(init.find("def sample() -> int: ...") != std::string::npos);
    JAGE_CHECK(init.find("import __init__") == std::string::npos);
    JAGE_CHECK(file(files, "_exports.py").find("from ._jage import sample as sample") != std::string::npos);
}

JAGE_TEST(generator, output_is_deterministic_and_complete) {
    const auto a = p::generate_files();
    const auto b = p::generate_files();
    JAGE_CHECK(a == b);
    std::vector<std::string> names;
    for (const auto& [n, t] : a) names.push_back(n);
    JAGE_CHECK(std::is_sorted(names.begin(), names.end()));
    for (const char* need : {"jage_generated.cpp", "jage_generated.hpp", "jage_generated_types_00.cpp", "jage_generated_types_00.hpp", "_jage/__init__.pyi", "_jage/cli.pyi", "_jage/types.pyi", "_jage/modules/__init__.pyi",
                             "_jage/modules/gen_fixture.pyi"})
        JAGE_CHECK(std::find(names.begin(), names.end(), need) != names.end());
    const std::string src = sources(a), types = file(a, "_jage/types.pyi"), cli = file(a, "_jage/cli.pyi");
    for (const s::Type* t : s::types()) {
        const std::string n(t->name);
        if (t->defaults == nullptr && t->fields.empty() && !t->is_component) {
            if (t->enum_entries.empty()) continue;
            JAGE_CHECK(src.find("nb::enum_<E_" + n + ">") != std::string::npos);
            JAGE_CHECK(types.find("class " + n + "(enum.IntEnum):") != std::string::npos);
            continue;
        }
        JAGE_CHECK(src.find("struct M_" + n + " {") != std::string::npos);
        JAGE_CHECK(src.find("bind_value_type<M_" + n + ">") != std::string::npos);
        JAGE_CHECK(types.find("class " + n + ":") != std::string::npos);
    }
    for (const jage::core::Command& c : jage::core::commands()) {
        JAGE_CHECK(src.find("run_cli(" + p::cpp_literal(c.name) + ", a)") != std::string::npos);
        JAGE_CHECK(cli.find("def " + p::cli_identifier(c.name) + "(*args: str) -> CliResult:") != std::string::npos);
    }
    JAGE_CHECK(p::cli_identifier("run") == "run_" && cli.find("def run(command: str, *args: str) -> CliResult:") != std::string::npos);
    for (const auto& [n, t] : a) {
        JAGE_CHECK(t.find("/Users/") == std::string::npos && t.find("/home/") == std::string::npos && t.find(":\\\\") == std::string::npos);
        JAGE_CHECK(t.find("\xe2\x80\x94") == std::string::npos && t.find("\xe2\x80\x93") == std::string::npos);
    }
}

JAGE_TEST(generator, modules_types_strings_and_layouts) {
    const auto files = p::generate_files();
    const std::string src = sources(files);
    JAGE_CHECK(src.find("module_namespace(m, \"gen_fixture\").attr(\"GenModuleThing\")") != std::string::npos);
    JAGE_CHECK(file(files, "_jage/modules/gen_fixture.pyi").find("from ..types import GenModuleThing as GenModuleThing") != std::string::npos);
    JAGE_CHECK(file(files, "_jage/modules/__init__.pyi").find("from . import gen_fixture as gen_fixture") != std::string::npos);
    JAGE_CHECK(src.find("def_prop_rw(\"name\", [](const M_GenEngineThing& s) { return ::jage::python::string_text(s.f_name); }") != std::string::npos);
    JAGE_CHECK(file(files, "_jage/types.pyi").find("    name: str\n") != std::string::npos);
    const s::Type* t = s::find_type(std::string_view("GenEngineThing"));
    JAGE_CHECK(t != nullptr);
    char hex[24];
    std::snprintf(hex, sizeof hex, "0x%016llx", static_cast<unsigned long long>(p::layout_hash(*t)));
    JAGE_CHECK(src.find(std::string(hex) + "ULL, &load_GenEngineThing") != std::string::npos);
    s::Type moved = *t;
    moved.fields[1].offset += 8;
    JAGE_CHECK(p::layout_hash(moved) != p::layout_hash(*t));
    s::Type renamed = *t;
    renamed.fields[0].name = "counter";
    JAGE_CHECK(p::layout_hash(renamed) != p::layout_hash(*t));

    // generated buffer loaders use revision-checked CachedField instead of a permanently bound static Field&
    JAGE_CHECK(src.find("static const ::jage::schema::Field&") == std::string::npos);
    JAGE_CHECK(src.find("static ::jage::python::CachedField cf = ::jage::python::CachedField{") != std::string::npos);
    JAGE_CHECK(src.find("cf.get()") != std::string::npos);
}

JAGE_TEST(generator, the_bindings_split_into_balanced_units_that_bind_each_type_once) {
    const auto one = p::generate_files(1), four = p::generate_files(4);
    JAGE_CHECK(four == p::generate_files(4));
    std::vector<std::string> units;
    std::size_t total = 0, largest = 0;
    for (const auto& [n, t] : four)
        if (n.starts_with("jage_generated_types_") && n.ends_with(".cpp")) {
            units.push_back(n);
            total += t.size();
            largest = std::max(largest, t.size());
        }
    JAGE_CHECK(units == std::vector<std::string>({"jage_generated_types_00.cpp", "jage_generated_types_01.cpp", "jage_generated_types_02.cpp", "jage_generated_types_03.cpp"}));
    JAGE_CHECK(file(four, "jage_generated.cpp").find("register_types_00(m, types);\n    register_types_01(m, types);\n    register_types_02(m, types);\n    register_types_03(m, types);\n") !=
               std::string::npos);
    // every struct bound once, the units holding contiguous runs of the single unit's order
    const std::string all = file(one, "jage_generated_types_00.cpp");
    std::vector<std::pair<std::size_t, std::size_t>> order;
    for (const s::Type* t : s::types()) {
        if (t->defaults == nullptr && t->fields.empty() && !t->is_component) continue;
        const std::string bind = "bind_value_type<M_" + std::string(t->name) + ">(";
        JAGE_CHECK(count(sources(four), bind) == 1 && count(all, bind) == 1);
        const std::string fn = "static JAGE_GENERATED_APART void bind_" + std::string(t->name) + "(";
        JAGE_CHECK(count(sources(four), fn) == 1 && count(sources(four), "    bind_" + std::string(t->name) + "(m, types);\n") == 1);
        for (std::size_t u = 0; u < units.size(); ++u)
            if (file(four, units[u]).find(bind) != std::string::npos) order.emplace_back(all.find(bind), u);
    }
    std::sort(order.begin(), order.end());
    for (std::size_t i = 1; i < order.size(); ++i) JAGE_CHECK(order[i - 1].second <= order[i].second);
    JAGE_CHECK(!order.empty() && order.back().second == units.size() - 1);
    JAGE_CHECK(largest < total / 2);
}

JAGE_TEST(generator, every_enum_and_every_cli_command_binds_in_a_function_of_its_own) {
    const auto files = p::generate_files(4, std::size_t{1} << 30);  // every command in one file
    const std::string main = file(files, "jage_generated.cpp"), cli = file(files, "jage_generated_cli_00.cpp");
    std::size_t enums = 0;
    for (const s::Type* t : s::types()) {
        if (t->defaults != nullptr || !t->fields.empty() || t->is_component || t->enum_entries.empty()) continue;
        ++enums;
        const std::string name(t->name);
        const std::string fn = "static JAGE_GENERATED_APART void bind_enum_" + name + "(";
        JAGE_CHECK(count(main, fn) == 1 && count(main, "    bind_enum_" + name + "(m, types);\n") == 1);
        const std::size_t at = main.find(fn);
        JAGE_CHECK(at != std::string::npos && main.find("nb::enum_<E_" + name + ">", at) < main.find("\n}\n", at));
    }
    JAGE_CHECK(enums > 0 && count(main, "static JAGE_GENERATED_APART void bind_enum_") == enums);
    std::size_t index = 0;
    for (const jage::core::Command& c : jage::core::commands()) {
        const std::string fn = "bind_cli_" + std::to_string(index++);
        const std::string head = "static JAGE_GENERATED_APART void " + fn + "(nb::module_& cli) {\n    cli.def(\"" + p::cli_identifier(c.name) + "\", ";
        JAGE_CHECK(count(cli, head) == 1 && count(cli, "    " + fn + "(cli);\n") == 1);
        const std::size_t at = cli.find(head);
        JAGE_CHECK(at != std::string::npos && count(cli.substr(at, cli.find("\n}\n", at) - at), "cli.def(") == 1);
    }
    JAGE_CHECK(index > 0 && count(cli, "static JAGE_GENERATED_APART void bind_cli_") == index);
}

// The commands' text decides about their own files alone: past the bound a next file takes the rest, and the main file only calls them.
JAGE_TEST(generator, commands_beyond_the_bound_fill_a_next_file_and_leave_the_main_file_alone) {
    const auto name = [](std::uint32_t f) { return "jage_generated_cli_0" + std::to_string(f) + ".cpp"; };
    const auto one = p::generate_files(2, std::size_t{1} << 30);
    const std::size_t shared = file(one, "jage_generated.hpp").size(), whole = shared + file(one, name(0)).size();
    JAGE_CHECK(count(file(one, "jage_generated.cpp"), "bind_cli_") == 0 && count(file(one, "jage_generated.cpp"), "    register_cli_") == 1);
    JAGE_CHECK(p::generate_files(2, whole) == one);
    const std::size_t bound = whole - 1;
    const auto two = p::generate_files(2, bound);
    JAGE_CHECK(two == p::generate_files(2, bound));
    JAGE_CHECK(count(file(two, "jage_generated.cpp"), "    register_cli_00(cli);\n    register_cli_01(cli);\n") == 1 && count(file(two, "jage_generated.cpp"), "    register_cli_") == 2);
    const std::string first = file(two, name(0)), second = file(two, name(1));
    JAGE_CHECK(shared + first.size() <= bound && shared + second.size() <= bound);
    const std::size_t commands = jage::core::commands().size();
    std::size_t before = 0;
    for (std::size_t i = 0; i < commands; ++i) {
        const std::string fn = "void bind_cli_" + std::to_string(i) + "(", call = "    bind_cli_" + std::to_string(i) + "(cli);\n";
        const bool here = count(first, fn) == 1;
        JAGE_CHECK(count(first, fn) + count(second, fn) == 1 && count(here ? first : second, call) == 1);
        JAGE_CHECK(!here || before == i);
        before += here ? 1 : 0;
    }
    JAGE_CHECK(before > 0 && before < commands);
    for (std::uint32_t f = 2; f < p::kBindingCliFiles; ++f) JAGE_CHECK(file(two, name(f)).find("nb::") == std::string::npos);
    const std::string error = p::binding_size_error({{"jage_generated.hpp", ""}, {name(7), "text"}}, 2, 3, 3);
    JAGE_CHECK(error.find(name(7) + " holds 4 bytes") != std::string::npos && error.find("raise kBindingCliFiles (now 8)") != std::string::npos);
}

JAGE_TEST(generator, a_compile_over_the_size_bound_fails_and_names_units_and_its_size) {
    const auto files = p::generate_files(2);
    JAGE_CHECK(p::binding_size_error(files, 2).empty());
    const std::size_t header = file(files, "jage_generated.hpp").size();
    const std::size_t size = header + file(files, "jage_generated_types_01.hpp").size() + file(files, "jage_generated_types_01.cpp").size();
    const std::string error = p::binding_size_error(files, 2, size - 1, std::size_t{1} << 30);
    JAGE_CHECK(error.find("jage_generated_types_0") != std::string::npos);
    JAGE_CHECK(error.find("raise --units (now 2") != std::string::npos);
    JAGE_CHECK(p::binding_size_error(files, 2, size, std::size_t{1} << 30).find("types_01") == std::string::npos);
    const std::string main = p::binding_size_error(files, 2, std::size_t{1} << 30, header);
    JAGE_CHECK(main.find("jage_generated.cpp holds ") != std::string::npos && main.find("--units does not shrink") != std::string::npos);
}

JAGE_TEST(generator, the_command_removes_its_units_beyond_the_count_and_nothing_else) {
    namespace pf = jage::platform;
    const jage::test::TempDir dir_tmp_1("python-units", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(pf::create_directories(dir));
    for (const char* name : {"jage_generated_types_05.cpp", "jage_generated_types_63.cpp", "jage_generated_types_05.hpp", "jage_generated_types_63.hpp", "jage_generated_types_5.cpp", "keep.cpp"})
        JAGE_CHECK(pf::write_text(pf::join(dir, name), "x"));
    const jage::core::Command* python = jage::core::find_command("python");
    JAGE_CHECK(python != nullptr);
    if (python == nullptr) return;
    const std::string_view args[] = {"--out", dir, "--units", "2"};
    JAGE_CHECK(jage::core::run_command(*python, args) == 0);
    JAGE_CHECK(pf::exists(pf::join(dir, "jage_generated_types_00.cpp")) && pf::exists(pf::join(dir, "jage_generated_types_01.cpp")));
    JAGE_CHECK(pf::exists(pf::join(dir, "jage_generated_types_00.hpp")) && pf::exists(pf::join(dir, "jage_generated_types_01.hpp")));
    JAGE_CHECK(!pf::exists(pf::join(dir, "jage_generated_types_05.cpp")) && !pf::exists(pf::join(dir, "jage_generated_types_63.cpp")));
    JAGE_CHECK(!pf::exists(pf::join(dir, "jage_generated_types_05.hpp")) && !pf::exists(pf::join(dir, "jage_generated_types_63.hpp")));
    JAGE_CHECK(pf::exists(pf::join(dir, "jage_generated_types_5.cpp")) && pf::exists(pf::join(dir, "keep.cpp")));
    const std::string_view none[] = {"--out", dir, "--units", "0"};
    JAGE_CHECK(jage::core::run_command(*python, none) == 1);
    JAGE_CHECK(pf::remove_directory(dir));
}

JAGE_TEST(generator, the_shared_header_names_no_schema_type_and_each_unit_header_only_what_its_unit_uses) {
    for (const std::uint32_t units : {std::uint32_t{1}, std::uint32_t{4}, p::kMaxBindingUnits}) {
        const auto files = p::generate_files(units);
        const std::string shared = file(files, "jage_generated.hpp");
        JAGE_CHECK(!shared.empty() && shared.size() * 4 <= p::kMaxBindingUnitText);
        for (const s::Type* t : s::types())
            JAGE_CHECK(shared.find("M_" + std::string(t->name)) == std::string::npos && shared.find("E_" + std::string(t->name)) == std::string::npos);
        std::size_t with_outer = 0;
        for (const auto& [n, unit] : files) {
            if (!n.starts_with("jage_generated_types_") || !n.ends_with(".cpp")) continue;
            const std::string header_name = n.substr(0, n.size() - 4) + ".hpp", header = file(files, header_name);
            JAGE_CHECK(unit.find("#include \"" + header_name + "\"\n") != std::string::npos && header.find("#include \"jage_generated.hpp\"\n") != std::string::npos);
            std::set<std::uint64_t> bound, mirrored;
            for (const s::Type* t : s::types()) {
                if (is_enum_type(*t)) continue;
                const std::string name(t->name);
                if (unit.find("bind_value_type<M_" + name + ">(") != std::string::npos) bound.insert(t->hash);
                if (header.find("struct M_" + name + " {") != std::string::npos) mirrored.insert(t->hash);
            }
            for (const s::Type* t : s::types()) {
                const std::string name(t->name);
                if (is_enum_type(*t)) {
                    // an enum only when a mirror of this header holds it
                    if (header.find("enum class E_" + name + " :") == std::string::npos) continue;
                    bool used = false;
                    for (const std::uint64_t m : mirrored) used = used || names_type(*s::find_type(m), t->hash, s::Kind::Enum);
                    JAGE_CHECK(used);
                    continue;
                }
                bool nested_in_mirror = false, nested_in_bound = false;
                for (const std::uint64_t m : mirrored) nested_in_mirror = nested_in_mirror || names_type(*s::find_type(m), t->hash, s::Kind::Struct);
                for (const std::uint64_t b : bound) nested_in_bound = nested_in_bound || names_type(*s::find_type(b), t->hash, s::Kind::Struct);
                const bool own = bound.contains(t->hash);
                JAGE_CHECK(mirrored.contains(t->hash) == (own || nested_in_mirror));
                JAGE_CHECK((header.find("void load_" + name + "(") != std::string::npos) == (own || nested_in_bound));
                JAGE_CHECK((header.find("void store_" + name + "(") != std::string::npos) == (own || nested_in_bound));
            }
            if (unit.find("bind_value_type<M_GenOuter>(") == std::string::npos) continue;
            ++with_outer;
            JAGE_CHECK(header.find("enum class E_GenMode :") < header.find("struct M_GenInner {") && header.find("struct M_GenInner {") < header.find("struct M_GenOuter {"));
            JAGE_CHECK(header.find("void load_GenInner(") != std::string::npos);
        }
        JAGE_CHECK(with_outer == 1 && count(sources(files), "struct M_GenOuter {") == 1);
        JAGE_CHECK(count(file(files, "jage_generated.cpp"), "enum class E_GenMode :") == 1);
    }
}
