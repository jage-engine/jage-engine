// The parts of an engine's name. A player links this file with package_manifest.cpp, so nothing of feeds and archives belongs here.
#include <string>
#include <string_view>

#include "jage/build/export_package.hpp"

namespace jage::build {
namespace {
// An engine's name (core::engine_key): its commit and, with engine modules, "-m" and 12 digits, of which a pin may give fewer.
struct EngineName {
    std::string_view commit, modules;
    bool with_modules = false;
};
EngineName engine_name_parts(std::string_view name) {
    const std::size_t at = name.rfind("-m");
    if (at == name.npos || at + 14 < name.size() || name.find_first_not_of("0123456789abcdef", at + 2) != name.npos) return {name, {}, false};
    return {name.substr(0, at), name.substr(at + 2), true};
}
bool lower_hex(std::string_view s) { return s.find_first_not_of("0123456789abcdef") == s.npos; }
}  // namespace

std::string_view engine_modules_part(std::string_view commit) noexcept { return engine_name_parts(commit).modules; }

bool engine_commit_unknown(std::string_view commit) noexcept {
    const EngineName n = engine_name_parts(commit);
    return n.commit == "unknown" && (!n.with_modules || n.modules.size() == 12);
}

bool feed_keep_commit_valid(std::string_view commit) noexcept {
    const EngineName n = engine_name_parts(commit);
    return n.commit.size() >= 7 && n.commit.size() <= 40 && lower_hex(n.commit) && (!n.with_modules || n.modules.size() == 12);
}

bool commit_pin_names(std::string_view commit, std::string_view pin) {
    if (pin.empty() || commit.empty()) return false;
    // a pin without the modules' part names the engine without modules
    const EngineName c = engine_name_parts(commit), p = engine_name_parts(pin);
    if (c.with_modules != p.with_modules || !c.modules.starts_with(p.modules)) return false;
    if (c.commit.starts_with(p.commit)) return true;
    return lower_hex(p.commit) && p.commit.size() > c.commit.size() && p.commit.size() <= 40 && p.commit.starts_with(c.commit);
}

std::string feed_system(std::string_view system, std::string_view commit) { return std::string(system) + (engine_modules_part(commit).empty() ? "" : "-modules"); }

}  // namespace jage::build
