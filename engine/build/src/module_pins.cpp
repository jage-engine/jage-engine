#include "jage/build/tool_home.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/packages.hpp"
#include "jage/core/json.hpp"
#include "tool_fields.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using detail::hex_text;
using detail::text_member;

bool parse_size(const Value* v, std::uint64_t& out) {
    if (v == nullptr || v->type() != Type::Int || v->as_int() < 0) return false;
    out = static_cast<std::uint64_t>(v->as_int());
    return true;
}

}  // namespace

bool tool_home_relative(std::string_view folder) noexcept {
    if (folder.empty() || folder.front() == '/') return false;
    while (!folder.empty()) {
        const std::size_t slash = folder.find('/');
        const std::string_view part = folder.substr(0, slash);
        if (part.empty() || part == "." || part == ".." || part.find_first_of("\\:") != std::string_view::npos) return false;
        if (std::any_of(part.begin(), part.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; })) return false;
        folder = slash == std::string_view::npos ? std::string_view() : folder.substr(slash + 1);
        if (slash != std::string_view::npos && folder.empty()) return false;
    }
    return true;
}

const ToolPart* ModuleTable::part(std::string_view id) const noexcept {
    for (const ToolPart& p : parts)
        if (p.id == id) return &p;
    return nullptr;
}

const ToolLicence* ModuleTable::licence(std::string_view id) const noexcept {
    for (const ToolLicence& l : licences)
        if (l.id == id) return &l;
    return nullptr;
}

std::string_view ModuleTable::keep(std::string s) { return strings_.emplace_back(std::move(s)); }

bool ModuleTable::read_pins(std::string_view text, std::string& error) {
    Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(text, doc, perr) || doc.type() != Type::Object || text_member(doc, "format") != kToolPinsFormat) { error = "the pins are no " + std::string(kToolPinsFormat) + " file"; return false; }
    const Value* modules = doc.find("modules");
    if (modules == nullptr || modules->type() != Type::Array) { error = "the pins have no modules"; return false; }
    for (const Value& m : modules->as_array()) {
        if (m.type() != Type::Object || text_member(m, "platform") != platform) continue;
        licence_source = text_member(m, "licence_source");
        licences.clear();
        parts.clear();
        if (const Value* ls = m.find("licences"); ls != nullptr && ls->type() == Type::Array)
            for (const Value& l : ls->as_array()) {
                const Value* accept = l.find("accept");
                licences.push_back(ToolLicence{keep(text_member(l, "id")), keep(text_member(l, "title")), keep(text_member(l, "terms_url")), accept != nullptr && accept->type() == Type::Bool && accept->as_bool()});
            }
        const Value* ps = m.find("parts");
        if (ps == nullptr || ps->type() != Type::Array) { error = "the pins of " + platform + " have no parts"; return false; }
        for (const Value& p : ps->as_array()) {
            std::vector<ToolArchive>& archives = archives_.emplace_back();
            std::vector<ToolVersionKey>& keys = keys_.emplace_back();
            if (const Value* as = p.find("archives"); as != nullptr && as->type() == Type::Array)
                for (const Value& a : as->as_array()) {
                    std::vector<std::string_view>& tools = tools_.emplace_back();
                    if (const Value* ts = a.find("tools"); ts != nullptr && ts->type() == Type::Array)
                        for (const Value& t : ts->as_array())
                            if (t.type() == Type::String) tools.push_back(keep(t.as_string()));
                    ToolArchive x{keep(text_member(a, "host")), keep(text_member(a, "url")), keep(text_member(a, "file")), keep(text_member(a, "sha256")), 0, 0, keep(text_member(a, "format")), 0,
                                  keep(text_member(a, "home_subpath")), tools};
                    if (!parse_size(a.find("size"), x.size) || x.size == 0) { error = "a pinned archive of " + platform + " has no size"; return false; }
                    if (x.sha256.size() != 64 || !hex_text(x.sha256)) { error = "the pinned archive " + std::string(x.file) + " of " + platform + " has no SHA-256 of 64 lowercase hex digits"; return false; }
                    if (x.file.empty() || !tool_home_relative(x.file) || x.file.find('/') != std::string_view::npos) { error = "the pinned archive of " + platform + " names no plain file '" + std::string(x.file) + "'"; return false; }
                    if (!x.home_subpath.empty() && !tool_home_relative(x.home_subpath)) { error = "the pinned archive " + std::string(x.file) + " has the subpath '" + std::string(x.home_subpath) + "', which leaves its folder"; return false; }
                    for (const std::string_view tool : tools)
                        if (!tool_home_relative(tool)) { error = "the pinned archive " + std::string(x.file) + " names the tool '" + std::string(tool) + "', which leaves its folder"; return false; }
                    (void)parse_size(a.find("unpacked"), x.unpacked);
                    if (const Value* s = a.find("strip"); s != nullptr && s->type() == Type::Int) x.strip = static_cast<int>(s->as_int());
                    archives.push_back(x);
                }
            if (const Value* ks = p.find("version_keys"); ks != nullptr && ks->type() == Type::Array)
                for (const Value& k : ks->as_array()) keys.push_back(ToolVersionKey{keep(text_member(k, "file")), keep(text_member(k, "key")), keep(text_member(k, "value"))});
            const Value* cs = p.find("csharp_only");
            const Value* shared = p.find("shared_folder");
            const Value* asked = p.find("on_request");
            parts.push_back(ToolPart{keep(text_member(p, "id")), keep(text_member(p, "title")), keep(text_member(p, "version")), keep(text_member(p, "licence")), keep(text_member(p, "folder")), archives, keys,
                                     cs != nullptr && cs->type() == Type::Bool && cs->as_bool(), shared != nullptr && shared->type() == Type::Bool && shared->as_bool(),
                                     asked != nullptr && asked->type() == Type::Bool && asked->as_bool()});
            const ToolPart& added = parts.back();
            if (added.id.empty() || added.version.empty()) { error = "a part of the pins of " + platform + " has no id or version"; return false; }
            if (platform.starts_with("package.")) {
                if (!added.licence.empty() && licence(added.licence) == nullptr) { error = "tool part licence is missing from licences"; return false; }
                const std::string prefix = "packages/" + platform.substr(8) + "/";
                if (!std::string_view(added.folder).starts_with(prefix) || added.folder.size() <= prefix.size()) {
                    error = "the part " + std::string(added.id) + " must be below " + prefix;
                    return false;
                }
            }
            if (!tool_home_relative(added.folder)) { error = "the part " + std::string(added.id) + " of " + platform + " has the folder '" + std::string(added.folder) + "', which is no folder below the tool home"; return false; }
            for (const ToolVersionKey& k : added.version_keys)
                if (!tool_home_relative(k.file)) { error = "the part " + std::string(added.id) + " of " + platform + " reads its version from '" + std::string(k.file) + "', which leaves its folder"; return false; }
        }
        return true;
    }
    return true;
}

bool package_module_table(const assets::GamePackage& package, ModuleTable& out, std::string& error) {
    out.platform = "package." + package.name;
    if (package.tool_parts.type() != Type::Object) { error = "package " + package.name + " has no tool_parts"; return false; }
    Object module{{"platform", Value(out.platform)}};
    for (const std::string_view key : {"licence_source", "licences", "parts"})
        if (const Value* member = package.tool_parts.find(key)) module.emplace_back(std::string(key), *member);
    const Value pins(Object{{"format", Value(kToolPinsFormat)}, {"version", Value(kToolFormatVersion)}, {"modules", Value(Array{Value(std::move(module))})}});
    return out.read_pins(core::json::write(pins), error);
}

}  // namespace jage::build
