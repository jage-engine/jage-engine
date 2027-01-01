#include "jage/core/engine_pin.hpp"

#include <algorithm>
#include <string>
#include <string_view>

#include "jage/core/semver.hpp"
#include "jage/core/version.hpp"

namespace jage::core {
namespace {

// the numbers of a version text, its build metadata left out
bool read_version(std::string_view text, SemVer& out) { return parse_semver(text.substr(0, text.find('+')), out); }

}  // namespace

bool engine_version_in_range(std::string_view version, std::string_view from, std::string_view below) {
    SemVer v, f, b;
    return read_version(version, v) && read_version(from, f) && read_version(below, b) && compare_semver(f, v) <= 0 && compare_semver(v, b) < 0;
}

bool engine_pin_commit_ok(std::string_view commit) noexcept {
    constexpr std::string_view kHex = "0123456789abcdef";
    const std::size_t modules = commit.find("-m");
    if (modules != std::string_view::npos && (commit.size() - modules != 14 || commit.find_first_not_of(kHex, modules + 2) != std::string_view::npos)) return false;
    commit = commit.substr(0, modules);
    return commit.size() >= 7 && commit.size() <= 40 && commit.find_first_not_of(kHex) == std::string_view::npos;
}

bool engine_pin_commit_matches(std::string_view a, std::string_view b) noexcept {
    if (!engine_pin_commit_ok(a) || !engine_pin_commit_ok(b)) return false;
    const std::size_t ma = std::min(a.find("-m"), a.size()), mb = std::min(b.find("-m"), b.size());
    const std::string_view ca = a.substr(0, ma), cb = b.substr(0, mb);
    return a.substr(ma) == b.substr(mb) && (ca.starts_with(cb) || cb.starts_with(ca));
}

bool engine_version_released(std::string_view version) {
    SemVer v;
    return read_version(version, v) && v.prerelease.empty();
}

bool engine_pin_names(const EnginePin& pin, std::string_view version, std::string_view commit) {
    if (!pin.commit.empty()) return engine_pin_commit_matches(pin.commit, commit);
    SemVer a, b;
    return read_version(pin.version, a) && read_version(version, b) && compare_semver(a, b) == 0;
}

std::string engine_pin_label(const EnginePin& pin) { return pin.commit.empty() ? pin.version : pin.version + "+" + pin.commit; }

std::string engine_pin_install_command(const EnginePin& pin) {
    return pin.commit.empty() ? "jage engine install --version " + pin.version : "jage engine install --commit " + pin.commit;
}

bool engine_pin_newer(const EnginePin& pin, std::string_view running_version, std::uint64_t running_revision) {
    SemVer a, b;
    const int order = read_version(pin.version, a) && read_version(running_version, b) ? compare_semver(a, b) : 0;
    return order > 0 || (order == 0 && running_revision > 0 && pin.revision > running_revision);
}

EnginePin current_engine_pin() {
    EnginePin p;
    const std::string c = engine_key();
    const bool named = engine_pin_commit_ok(c);
    if (!named && !engine_version_released(version_name())) return p;
    p.version = std::string(version_name());
    if (named) p.commit = std::string(c);
    p.revision = build_revision();
    p.present = true;
    return p;
}

bool parse_engine_pin(const json::Value& project_json, EnginePin& out, std::string& error) {
    out = EnginePin{};
    error.clear();
    if (project_json.type() != json::Type::Object) return true;
    const json::Value* eng = project_json.find("engine");
    if (eng == nullptr || eng->is_null()) return true;
    if (eng->type() != json::Type::Object) {
        error = "project.json: member 'engine' must be an object";
        return false;
    }
    for (const auto& [k, _] : eng->as_object()) {
        if (k != "version" && k != "commit" && k != "revision" && k != "compatible") {
            error = "project.json: unknown member 'engine." + k + "'";
            return false;
        }
    }
    const json::Value* ver = eng->find("version");
    if (ver == nullptr || ver->type() != json::Type::String) {
        error = "project.json: member 'engine.version' must be a SemVer string";
        return false;
    }
    SemVer parsed_ver;
    if (!read_version(ver->as_string(), parsed_ver)) {
        error = "project.json: member 'engine.version' (" + ver->as_string() + ") is not a valid SemVer";
        return false;
    }
    const json::Value* commit = eng->find("commit");
    if (commit != nullptr && (commit->type() != json::Type::String || !engine_pin_commit_ok(commit->as_string()))) {
        error = "project.json: member 'engine.commit' must be 7 to 40 lowercase hex digits, with -m and 12 more for an engine with modules";
        return false;
    }
    if (commit == nullptr && !parsed_ver.prerelease.empty()) {
        error = "project.json: member 'engine.commit' is missing: " + ver->as_string() + " is a development version, which only its commit names";
        return false;
    }
    std::uint64_t rev = 0;
    if (const json::Value* r = eng->find("revision")) {
        if (r->type() != json::Type::Int || r->as_int() < 0) {
            error = "project.json: member 'engine.revision' must be a non-negative integer";
            return false;
        }
        rev = static_cast<std::uint64_t>(r->as_int());
    }
    std::string c_from, c_below;
    if (const json::Value* comp = eng->find("compatible")) {
        if (comp->type() != json::Type::Object) {
            error = "project.json: member 'engine.compatible' must be an object";
            return false;
        }
        for (const auto& [k, _] : comp->as_object()) {
            if (k != "from" && k != "below") {
                error = "project.json: unknown member 'engine.compatible." + k + "'";
                return false;
            }
        }
        const json::Value* f = comp->find("from");
        const json::Value* b = comp->find("below");
        SemVer sf, sb;
        if (f == nullptr || f->type() != json::Type::String || !read_version(f->as_string(), sf)) {
            error = "project.json: member 'engine.compatible.from' must be a SemVer string";
            return false;
        }
        if (b == nullptr || b->type() != json::Type::String || !read_version(b->as_string(), sb)) {
            error = "project.json: member 'engine.compatible.below' must be a SemVer string";
            return false;
        }
        if (compare_semver(sf, sb) >= 0) {
            error = "project.json: member 'engine.compatible' requires 'from' below 'below'";
            return false;
        }
        c_from = f->as_string();
        c_below = b->as_string();
    }
    out.version = ver->as_string();
    if (commit != nullptr) out.commit = commit->as_string();
    out.revision = rev;
    out.compatible_from = std::move(c_from);
    out.compatible_below = std::move(c_below);
    out.present = true;
    return true;
}

json::Value engine_pin_json(const EnginePin& pin) {
    if (!pin.present) return json::Value(nullptr);
    json::Object o;
    o.emplace_back("version", json::Value(pin.version));
    if (!pin.commit.empty()) o.emplace_back("commit", json::Value(pin.commit));
    if (pin.revision > 0) o.emplace_back("revision", json::Value(static_cast<std::int64_t>(pin.revision)));
    if (!pin.compatible_from.empty() && !pin.compatible_below.empty()) {
        json::Object c;
        c.emplace_back("from", json::Value(pin.compatible_from));
        c.emplace_back("below", json::Value(pin.compatible_below));
        o.emplace_back("compatible", json::Value(std::move(c)));
    }
    return json::Value(std::move(o));
}

EnginePinCheck evaluate_engine_pin(const EnginePin& pin, std::string_view running_version, std::string_view running_commit,
                                   std::uint64_t running_revision, std::string_view installed_folder,
                                   std::string_view installed_commit, std::string_view command_hint, std::span<const std::string> several) {
    EnginePinCheck r;
    r.pin = pin;
    r.installed_folder = std::string(installed_folder);
    r.installed_commit = std::string(installed_commit);
    if (!pin.present) {
        r.state = EnginePinState::Unpinned;
        return r;
    }
    if (engine_pin_names(pin, running_version, running_commit)) {
        r.state = EnginePinState::Match;
        return r;
    }
    r.newer = engine_pin_newer(pin, running_version, running_revision);
    if (!pin.compatible_from.empty() && !pin.compatible_below.empty() &&
        engine_version_in_range(running_version, pin.compatible_from, pin.compatible_below) && !r.newer) {
        r.state = EnginePinState::Compatible;
        return r;
    }
    const std::string cmd = command_hint.empty() ? std::string("<command>") : std::string(command_hint);
    EnginePin running;
    running.version = std::string(running_version);
    running.commit = std::string(running_commit);
    const std::string needs = "this project needs JAGE " + engine_pin_label(pin) + ", this is " + engine_pin_label(running) + ": ";
    const bool nameless = !engine_pin_commit_ok(running_commit) && !engine_version_released(running_version);
    const std::string move = r.newer    ? std::string("; this engine is older and cannot take the project")
                             : nameless ? std::string("; this engine was built outside a checkout and names no commit, so the project cannot move to it: JAGE_ENGINE_PIN=ignore opens it as it is")
                                        : std::string("; jage project update moves the project to this engine (--dry-run shows the move)");
    if (!installed_folder.empty()) {
        r.state = EnginePinState::MismatchInstalled;
        r.fix = "jage engine exec " + (installed_commit.empty() ? pin.commit : std::string(installed_commit)) + " " + cmd;
        r.message = needs + r.fix + " runs it, which is installed" + move;
        return r;
    }
    if (several.size() > 1) {
        r.state = EnginePinState::MismatchInstalled;
        r.fix = "jage engine exec " + several[0] + " " + cmd;
        r.message = needs + "it names " + std::to_string(several.size()) + " installed engines, " + several[0] + " and " + several[1] + (several.size() > 2 ? " among them" : "") + ": " + r.fix + " runs the first" + move;
        return r;
    }
    r.state = r.newer ? EnginePinState::NewerNotInstalled : EnginePinState::Older;
    r.fix = engine_pin_install_command(pin);
    r.message = needs + r.fix + " installs it" + move;
    return r;
}

std::string_view engine_pin_state_name(EnginePinState state) noexcept {
    switch (state) {
        case EnginePinState::Unpinned: return "unpinned";
        case EnginePinState::Match: return "match";
        case EnginePinState::Compatible: return "compatible";
        case EnginePinState::MismatchInstalled: return "mismatch_installed";
        case EnginePinState::NewerNotInstalled: return "newer_not_installed";
        case EnginePinState::Older: return "older";
    }
    return "unknown";
}

}  // namespace jage::core
