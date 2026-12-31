#include "jage/build/start_set.hpp"

#include "json_members.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {
constexpr std::int64_t kVersion = 1;
}  // namespace

std::string start_set_line(const StartSet& s) {
    const std::string left = s.missing.empty() ? std::string() : ": " + s.missing + (s.cure.empty() ? "" : " (" + s.cure + ")");
    if (s.programs == 0) return "this engine brings no shader compiled, a first start compiles them" + left;
    std::string line = "this engine brings the " + std::to_string(s.programs) + " shaders of a start compiled for " + s.target;
    if (s.target != "metal") return line + left;
    if (s.libraries == s.programs) return line + ", each as a Metal library" + left;
    return line + ", " + (s.libraries == 0 ? std::string("none") : std::to_string(s.libraries)) + " of them as a Metal library, so a first start on a Mac compiles the rest from text" + left;
}

std::string start_set_text(const StartSet& s) {
    using core::json::Value;
    core::json::Array devices(s.devices.begin(), s.devices.end());
    return core::json::write(Value(core::json::Object{{"format", Value(kStartSetFormat)}, {"version", Value(kVersion)}, {"line", Value(start_set_line(s))}, {"target", Value(s.target)},
                                                      {"programs", Value(s.programs)}, {"libraries", Value(s.libraries)}, {"compiler", Value(s.compiler)}, {"devices", Value(std::move(devices))},
                                                      {"missing", Value(s.missing)}, {"cure", Value(s.cure)}}));
}

bool read_start_set(std::string_view folder, StartSet& out, std::string* why) {
    out = StartSet{};
    const std::string file = platform::join(folder, kStartSetFile);
    std::string text, error;
    if (!platform::read_text(file, text)) {
        if (why != nullptr) *why = "the engine says nothing of the shaders it brings, there is no " + file;
        return false;
    }
    core::json::Value v;
    core::json::ParseError perr;
    const core::json::Value* devices = nullptr;
    std::int64_t version = 0;
    StartSet s;
    const bool reads = core::json::parse(text, v, perr) && detail::object_at(v, "it", error) && detail::string_or_empty(v, "format") == kStartSetFormat && detail::int_member(v, "version", "it", version, error) &&
                       version == kVersion && detail::string_member(v, "target", "it", s.target, error) && detail::size_member(v, "programs", "it", s.programs, error) &&
                       detail::size_member(v, "libraries", "it", s.libraries, error) && detail::string_member(v, "compiler", "it", s.compiler, error) &&
                       detail::array_member(v, "devices", "it", devices, error) && detail::string_member(v, "missing", "it", s.missing, error) && detail::string_member(v, "cure", "it", s.cure, error);
    if (!reads) {
        if (why != nullptr) *why = file + " is not used: " + (error.empty() ? "it is of another form" : error);
        return false;
    }
    for (const core::json::Value& d : devices->as_array()) s.devices.push_back(d.as_string());
    out = std::move(s);
    return true;
}

}  // namespace jage::build
