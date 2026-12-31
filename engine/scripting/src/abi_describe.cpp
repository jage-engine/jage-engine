// The ABI lists as data for the generators and the layout hash (abi.h).
#include <string>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/scripting/abi_layout.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::scripting {
namespace {

struct RawFunction {
    const char* ret;
    const char* name;
    const char* params;
    const char* doc;
};
#define JAGE_ABI_RAW(ret, name, params, doc) RawFunction{#ret, #name, #params, doc},
constexpr RawFunction kFunctions[] = {JAGE_ABI_FUNCTIONS(JAGE_ABI_RAW)};
#undef JAGE_ABI_RAW

struct RawStruct {
    const char* name;
    const char* fields;
    std::uint32_t size;
};
#define JAGE_ABI_RAW_FIELD(type, name) #type " " #name ";"
#define JAGE_ABI_RAW_STRUCT(Name, LIST) RawStruct{#Name, LIST(JAGE_ABI_RAW_FIELD), sizeof(Name)},
constexpr RawStruct kStructs[] = {JAGE_ABI_STRUCTS(JAGE_ABI_RAW_STRUCT)};
#undef JAGE_ABI_RAW_STRUCT
#undef JAGE_ABI_RAW_FIELD

std::string trim(std::string_view s) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return std::string(s);
}

// "const uint64_t* types" -> {"const uint64_t*", "types"}
AbiParam split(std::string_view decl) {
    const std::string d = trim(decl);
    const std::size_t at = d.find_last_of(" *");
    return AbiParam{trim(std::string_view(d).substr(0, at + 1)), d.substr(at + 1)};
}

std::vector<AbiFunction> build_functions() {
    std::vector<AbiFunction> out;
    for (const RawFunction& r : kFunctions) {
        AbiFunction f{r.ret, r.name, r.doc, {}};
        std::string_view p(r.params);
        p.remove_prefix(1);
        p.remove_suffix(1);
        if (trim(p) != "void")
            while (!p.empty()) {
                const std::size_t comma = p.find(',');
                f.params.push_back(split(p.substr(0, comma)));
                if (comma == std::string_view::npos) break;
                p.remove_prefix(comma + 1);
            }
        out.push_back(std::move(f));
    }
    return out;
}

std::vector<AbiStruct> build_structs() {
    std::vector<AbiStruct> out;
    for (const RawStruct& r : kStructs) {
        AbiStruct s{r.name, {}, r.size};
        std::string_view f(r.fields);
        while (!f.empty()) {
            const std::size_t semi = f.find(';');
            s.fields.push_back(split(f.substr(0, semi)));
            f.remove_prefix(semi + 1);
        }
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace

std::span<const AbiFunction> abi_functions() {
    static const std::vector<AbiFunction> f = build_functions();
    return f;
}

std::span<const AbiStruct> abi_structs() {
    static const std::vector<AbiStruct> s = build_structs();
    return s;
}

std::uint64_t abi_layout() noexcept { return kAbiLayout; }

}  // namespace jage::scripting
