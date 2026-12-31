#include "textures_by_path.hpp"
#include "jage/build/build.hpp"

#include <algorithm>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "jage/assets/assets.hpp"
#include "jage/assets/packages.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/project_xml.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

std::string normalize_folder_prefix(std::string_view raw, std::string& error) {
    std::string s = platform::normalize(raw);
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    while (!s.empty() && s.back() == '/') s.pop_back();
    if (s.starts_with("./")) s.erase(0, 2);
    if (s == "assets") { error = "folder prefix must name a folder below assets/, not assets itself (use \"all\" for every texture)"; return {}; }
    if (s.starts_with("assets/")) s.erase(0, 7);
    if (s.empty()) { error = "folder prefix must not be empty"; return {}; }
    if (platform::is_absolute(raw)) { error = "folder prefix must be relative to assets/: " + std::string(raw); return {}; }
    std::string folded;
    if (!platform::fold_relative(s, folded, error) || folded.empty()) {
        error = "invalid folder prefix \"" + std::string(raw) + "\": " + error;
        return {};
    }
    return folded;
}

bool has_non_texture_extension(std::string_view s) {
    std::string low(s);
    for (char& c : low) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    constexpr std::string_view kNonTex[] = {
        ".uss", ".uxml", ".xml", ".html", ".json", ".wav", ".ogg", ".flac", ".mp3",
        ".glb", ".gltf", ".fbx", ".obj", ".vox", ".ttf", ".otf", ".prefab", ".scene",
        ".txt", ".cfg", ".yaml", ".toml", ".slang", ".hlsl", ".cs", ".cpp", ".hpp", ".h", ".bin", ".mtl", ".mp4", ".webm",
    };
    for (const std::string_view ext : kNonTex) if (low.ends_with(ext)) return true;
    return false;
}

bool is_hex16(std::string_view s) {
    if (s.size() != 16) return false;
    for (const char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

std::string resolve_texture_literal(const assets::Database& db, std::string_view kind, std::string_view lit, bool& matched_non_texture) {
    matched_non_texture = false;
    if (lit.empty()) return {};
    const auto manifest = db.manifest_snapshot();
    auto check_id = [&](assets::AssetId id) -> std::string {
        if (!id.valid()) return {};
        const assets::AssetId resolved = manifest != nullptr ? manifest->resolve(id) : db.resolve_id(id);
        if (const auto rec = db.find(resolved)) {
            if (rec->kind == assets::Kind::Texture) return rec->path;
            matched_non_texture = true;
            return {};
        }
        if (manifest != nullptr) {
            if (const auto part = manifest->find_part(resolved); part.first != nullptr) {
                if (const auto rec = db.find(part.first->id)) {
                    if (rec->kind == assets::Kind::Texture) return rec->path;
                    matched_non_texture = true;
                    return {};
                }
            }
        }
        return {};
    };
    if (kind == "id") {
        if (const assets::AssetId parsed = assets::AssetId::parse(lit); parsed.valid()) return check_id(parsed);
        return {};
    }
    if (kind == "legacy") {
        std::string_view g = lit;
        if (g.starts_with("guid:")) g.remove_prefix(5);
        if (manifest != nullptr)
            if (const assets::ManifestEntry* me = manifest->find_legacy(g)) return check_id(me->id);
        return {};
    }
    if (kind == "resource") {
        if (manifest != nullptr) {
            const std::vector<const assets::ManifestEntry*> found = manifest->find_resources(lit);
            for (const assets::ManifestEntry* me : found) {
                if (const auto rec = db.find(me->id)) {
                    if (rec->kind == assets::Kind::Texture) return rec->path;
                    matched_non_texture = true;
                }
            }
        }
        return {};
    }
    std::string rel = platform::normalize(lit);
    if (rel.starts_with("asset:")) rel.erase(0, 6);
    if (rel.starts_with("assets/")) rel.erase(0, 7);
    if (const auto rec = db.find_path(rel)) {
        if (rec->kind == assets::Kind::Texture) return rec->path;
        matched_non_texture = true;
        return {};
    }
    if (is_hex16(rel)) return check_id(assets::AssetId::parse(rel));
    if (has_non_texture_extension(rel)) matched_non_texture = true;
    return {};
}

enum class TokKind : std::uint8_t { Ident, String, DynamicString, Number, Punct };
struct Token {
    TokKind kind = TokKind::Punct;
    std::string text;
    std::size_t line = 1;
};

bool is_ident_start(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool is_ident_char(char c) { return is_ident_start(c) || (c >= '0' && c <= '9'); }

std::vector<Token> tokenize(std::string_view src, bool is_csharp) {
    std::vector<Token> out;
    std::size_t i = 0, line = 1;
    const std::size_t n = src.size();
    while (i < n) {
        const char c = src[i];
        if (c == '\n') { ++line; ++i; continue; }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') { ++i; continue; }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            i += 2;
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) { if (src[i] == '\n') ++line; ++i; }
            if (i + 1 < n) i += 2;
            continue;
        }
        if (is_csharp && (c == '$' || c == '@') && i + 1 < n) {
            bool interp = false, verb = false;
            std::size_t j = i;
            while (j < n && (src[j] == '$' || src[j] == '@')) {
                if (src[j] == '$') interp = true;
                if (src[j] == '@') verb = true;
                ++j;
            }
            if (j < n && src[j] == '"') {
                const std::size_t start_line = line;
                std::size_t q = j;
                while (q < n && src[q] == '"') ++q;
                const std::size_t qcount = q - j;
                if (qcount >= 3) {
                    i = q;
                    std::string val;
                    while (i < n) {
                        if (src[i] == '"') {
                            std::size_t eq = i;
                            while (eq < n && src[eq] == '"') ++eq;
                            if (eq - i >= qcount) { i = eq; break; }
                            val.append(src.substr(i, eq - i));
                            i = eq;
                            continue;
                        }
                        if (src[i] == '\n') ++line;
                        val.push_back(src[i++]);
                    }
                    out.push_back({interp ? TokKind::DynamicString : TokKind::String, std::move(val), start_line});
                    continue;
                }
                i = j + 1;
                std::string val;
                while (i < n) {
                    if (src[i] == '\n') ++line;
                    if (verb) {
                        if (src[i] == '"') {
                            if (i + 1 < n && src[i + 1] == '"') { val.push_back('"'); i += 2; continue; }
                            ++i;
                            break;
                        }
                        val.push_back(src[i++]);
                    } else {
                        if (src[i] == '\\' && i + 1 < n) {
                            ++i;
                            if (src[i] == '\n') ++line;
                            val.push_back(src[i++]);
                            continue;
                        }
                        if (src[i] == '"') { ++i; break; }
                        val.push_back(src[i++]);
                    }
                }
                out.push_back({interp ? TokKind::DynamicString : TokKind::String, std::move(val), start_line});
                continue;
            }
        }
        if (!is_csharp && c == 'R' && i + 1 < n && src[i + 1] == '"') {
            const std::size_t start_line = line;
            const std::size_t open = src.find('(', i + 2);
            if (open != std::string_view::npos && open - (i + 2) <= 16) {
                const std::string delim = ")" + std::string(src.substr(i + 2, open - (i + 2))) + "\"";
                const std::size_t close = src.find(delim, open + 1);
                const std::size_t body_end = close == std::string_view::npos ? n : close;
                for (std::size_t k = open + 1; k < body_end; ++k) if (src[k] == '\n') ++line;
                out.push_back({TokKind::String, std::string(src.substr(open + 1, body_end - (open + 1))), start_line});
                i = close == std::string_view::npos ? n : close + delim.size();
                continue;
            }
        }
        if (c == '"') {
            const std::size_t start_line = line;
            if (is_csharp && i + 2 < n && src[i + 1] == '"' && src[i + 2] == '"') {
                std::size_t q = i;
                while (q < n && src[q] == '"') ++q;
                const std::size_t qcount = q - i;
                i = q;
                std::string val;
                while (i < n) {
                    if (src[i] == '"') {
                        std::size_t eq = i;
                        while (eq < n && src[eq] == '"') ++eq;
                        if (eq - i >= qcount) { i = eq; break; }
                        val.append(src.substr(i, eq - i));
                        i = eq;
                        continue;
                    }
                    if (src[i] == '\n') ++line;
                    val.push_back(src[i++]);
                }
                out.push_back({TokKind::String, std::move(val), start_line});
                continue;
            }
            ++i;
            std::string val;
            while (i < n) {
                if (src[i] == '\n') ++line;
                if (src[i] == '\\' && i + 1 < n) {
                    ++i;
                    if (src[i] == '\n') ++line;
                    val.push_back(src[i++]);
                    continue;
                }
                if (src[i] == '"') { ++i; break; }
                val.push_back(src[i++]);
            }
            out.push_back({TokKind::String, std::move(val), start_line});
            continue;
        }
        if (c == '\'') {
            ++i;
            while (i < n) {
                if (src[i] == '\n') ++line;
                if (src[i] == '\\' && i + 1 < n) { i += 2; continue; }
                if (src[i] == '\'') { ++i; break; }
                ++i;
            }
            out.push_back({TokKind::Number, "0", line});
            continue;
        }
        if (is_ident_start(c)) {
            const std::size_t start = i;
            while (i < n && is_ident_char(src[i])) ++i;
            out.push_back({TokKind::Ident, std::string(src.substr(start, i - start)), line});
            continue;
        }
        if (c >= '0' && c <= '9') {
            const std::size_t start = i;
            while (i < n && (is_ident_char(src[i]) || src[i] == '\'' || src[i] == '.')) ++i;
            out.push_back({TokKind::Number, std::string(src.substr(start, i - start)), line});
            continue;
        }
        if (c == '?' && i + 2 < n && src[i + 1] == '?' && src[i + 2] == '=') {
            out.push_back({TokKind::Punct, "?\?=", line});
            i += 3;
            continue;
        }
        if ((c == '-' && i + 1 < n && (src[i + 1] == '>' || src[i + 1] == '=' || src[i + 1] == '-')) ||
            (c == '+' && i + 1 < n && (src[i + 1] == '=' || src[i + 1] == '+')) ||
            (c == ':' && i + 1 < n && src[i + 1] == ':') ||
            (c == '=' && i + 1 < n && (src[i + 1] == '>' || src[i + 1] == '=')) ||
            (c == '?' && i + 1 < n && src[i + 1] == '.') ||
            ((c == '!' || c == '<' || c == '>' || c == '*' || c == '/' || c == '%' || c == '&' || c == '|' || c == '^') && i + 1 < n && src[i + 1] == '=')) {
            out.push_back({TokKind::Punct, std::string(src.substr(i, 2)), line});
            i += 2;
            continue;
        }
        out.push_back({TokKind::Punct, std::string(1, c), line});
        ++i;
    }
    return out;
}

std::size_t match_close(const std::vector<Token>& t, std::size_t open, std::string_view l, std::string_view r) {
    int depth = 0;
    for (std::size_t i = open; i < t.size(); ++i) {
        if (t[i].kind == TokKind::Punct && t[i].text == l) ++depth;
        else if (t[i].kind == TokKind::Punct && t[i].text == r) {
            if (--depth == 0) return i;
        }
    }
    return t.size();
}

std::vector<std::pair<std::size_t, std::size_t>> split_args(const std::vector<Token>& t, std::size_t open, std::size_t close) {
    std::vector<std::pair<std::size_t, std::size_t>> args;
    if (open + 1 >= close) return args;
    int dp = 0, db = 0, dk = 0;
    std::size_t start = open + 1;
    for (std::size_t i = open + 1; i < close; ++i) {
        if (t[i].kind == TokKind::Punct) {
            if (t[i].text == "(") ++dp;
            else if (t[i].text == ")") --dp;
            else if (t[i].text == "{") ++db;
            else if (t[i].text == "}") --db;
            else if (t[i].text == "[") ++dk;
            else if (t[i].text == "]") --dk;
            else if (t[i].text == "," && dp == 0 && db == 0 && dk == 0) {
                args.emplace_back(start, i);
                start = i + 1;
            }
        }
    }
    args.emplace_back(start, close);
    return args;
}

bool is_member_op(const Token& tok) {
    return tok.kind == TokKind::Punct && (tok.text == "." || tok.text == "->" || tok.text == "::" || tok.text == "?.");
}

bool is_find_method(std::string_view m, std::string_view& kind) {
    if (m == "FindPath") { kind = "path"; return true; }
    if (m == "Find") { kind = "id"; return true; }
    if (m == "FindLegacy") { kind = "legacy"; return true; }
    if (m == "FindResource") { kind = "resource"; return true; }
    return false;
}

bool is_known_non_texture_consumer(std::string_view owner, std::string_view method) {
    if (method == "FromAsset") {
        return owner == "StyleSheet" || owner == "PanelSettings" || owner == "Mesh" || owner == "Material" ||
               owner == "Sprite" || owner == "AudioClip" || owner == "Font";
    }
    if (owner == "AudioClip" && method == "Load") return true;
    if (owner == "TextAsset" && method == "Load") return true;
    if (owner == "Assets" && (method == "Text" || method == "Bytes" || method == "IsBound" || method == "Name" || method == "Path")) return true;
    if (owner == "Sequences" && method == "Play") return true;
    if (owner == "Renderers" && (method == "SetMesh" || method == "SetMaterial")) return true;
    if (owner == "Sprites" && method == "Preload") return true;
    return false;
}

bool is_non_texture_field(std::string_view name) {
    return name == "material" || name == "trail_material" || name == "interior_material" || name == "mesh" ||
           name == "clip" || name == "markup" || name == "stylesheet" || name == "font" || name == "prefab" ||
           name == "scene" || name == "sprite" || name == "audio";
}

bool parse_hex_number_id(std::string_view s, assets::AssetId& out) {
    if (!(s.starts_with("0x") || s.starts_with("0X"))) return false;
    s.remove_prefix(2);
    std::string hex;
    for (const char c : s) {
        if (c == '\'' || c == '_') continue;
        if (c == 'u' || c == 'U' || c == 'l' || c == 'L') break;
        hex.push_back(c);
    }
    if (hex.empty() || hex.size() > 16) return false;
    while (hex.size() < 16) hex.insert(hex.begin(), '0');
    out = assets::AssetId::parse(hex);
    return out.valid();
}

bool is_assign_op(const Token& tok) {
    if (tok.kind != TokKind::Punct) return false;
    return tok.text == "=" || tok.text == "+=" || tok.text == "-=" || tok.text == "*=" || tok.text == "/=" ||
           tok.text == "%=" || tok.text == "&=" || tok.text == "|=" || tok.text == "^=" || tok.text == "?" "?=";
}

bool is_inc_dec(const Token& tok) {
    return tok.kind == TokKind::Punct && (tok.text == "++" || tok.text == "--");
}

bool is_safe_prev_ident(std::string_view text) {
    return text == "return" || text == "throw" || text == "case" || text == "yield" ||
           text == "await" || text == "typeof" || text == "nameof" || text == "new";
}

struct ScannedFile {
    std::string rel;
    bool is_csharp = true;
    std::vector<Token> tokens;
};

struct UniqueConst {
    std::string value;
    std::string owner_type;
};

bool is_ident_shadowed_or_written(const std::vector<Token>& t, std::size_t k, bool allow_type_decl) {
    const std::size_t n = t.size();
    if (k >= 1) {
        const Token& prev = t[k - 1];
        if (prev.kind == TokKind::Ident) {
            const bool safe_type = allow_type_decl &&
                (prev.text == "class" || prev.text == "struct" || prev.text == "record" || prev.text == "namespace" ||
                 prev.text == "using" || prev.text == "is" || prev.text == "as" || prev.text == "public" ||
                 prev.text == "private" || prev.text == "protected" || prev.text == "internal" || prev.text == "static" ||
                 prev.text == "sealed" || prev.text == "partial" || prev.text == "abstract" || prev.text == "override" ||
                 prev.text == "virtual" || prev.text == "extern" || prev.text == "readonly");
            if (!is_safe_prev_ident(prev.text) && !safe_type) return true;
        } else if (prev.kind == TokKind::Punct &&
                   (prev.text == "}" || prev.text == "]" || prev.text == ">" || prev.text == "*" ||
                    prev.text == "&" || prev.text == "?" || prev.text == ")")) {
            return true;
        }
    }
    if (k + 1 < n) {
        const Token& next = t[k + 1];
        if (is_assign_op(next) || is_inc_dec(next) ||
            (next.kind == TokKind::Punct && (next.text == "=>" || next.text == ":" || (!allow_type_decl && next.text == "("))))
            return true;
    }
    if (k >= 1 && t[k - 1].kind == TokKind::Punct && (t[k - 1].text == "(" || t[k - 1].text == ",")) {
        std::size_t scan = k;
        int depth = 0;
        while (scan > 0) {
            --scan;
            if (t[scan].kind != TokKind::Punct) continue;
            if (t[scan].text == ")") { ++depth; continue; }
            if (t[scan].text == "(") {
                if (depth > 0) { --depth; continue; }
                const std::size_t close = match_close(t, scan, "(", ")");
                if (close + 1 < n &&
                    (is_assign_op(t[close + 1]) ||
                     (t[close + 1].kind == TokKind::Punct && t[close + 1].text == "=>") ||
                     (t[close + 1].kind == TokKind::Ident && t[close + 1].text == "in")))
                    return true;
                if (scan >= 1 && t[scan - 1].kind == TokKind::Ident && (t[scan - 1].text == "is" || t[scan - 1].text == "var"))
                    return true;
                if (scan >= 1 && t[scan - 1].kind == TokKind::Punct && (t[scan - 1].text == "(" || t[scan - 1].text == ","))
                    continue;
                break;
            }
            if (depth == 0 && (t[scan].text == ";" || t[scan].text == "{" || t[scan].text == "}")) break;
        }
    }
    return false;
}

// Project-wide unique `const string` (C#) / `constexpr` string (C++) table.
// Any name declared more than once, assigned, or used as a parameter, local, field, lambda or pattern variable anywhere is excluded.
std::unordered_map<std::string, UniqueConst> collect_unique_const_strings(const std::vector<ScannedFile>& files) {
    std::unordered_map<std::string, UniqueConst> values;
    std::unordered_map<std::string, std::size_t> counts;
    std::unordered_map<std::string, std::pair<std::size_t, std::size_t>> locs;

    for (std::size_t fi = 0; fi < files.size(); ++fi) {
        const std::vector<Token>& t = files[fi].tokens;
        const std::size_t n = t.size();
        std::vector<std::string> brace_owners;
        std::string pending_owner;
        int paren_depth = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (t[i].kind == TokKind::Punct) {
                if (t[i].text == "(") { ++paren_depth; continue; }
                if (t[i].text == ")") { if (paren_depth > 0) --paren_depth; continue; }
                if (t[i].text == ";" && paren_depth == 0) { pending_owner.clear(); continue; }
                if (t[i].text == "{") { brace_owners.push_back(pending_owner); pending_owner.clear(); continue; }
                if (t[i].text == "}") { if (!brace_owners.empty()) brace_owners.pop_back(); continue; }
                continue;
            }
            if (t[i].kind == TokKind::Ident &&
                (t[i].text == "class" || t[i].text == "struct" || t[i].text == "record" || t[i].text == "namespace") &&
                !(i >= 1 && t[i - 1].kind == TokKind::Ident && t[i - 1].text == "enum") &&
                i + 1 < n && t[i + 1].kind == TokKind::Ident) {
                if (t[i].text == "record" && (t[i + 1].text == "class" || t[i + 1].text == "struct") &&
                    i + 2 < n && t[i + 2].kind == TokKind::Ident) {
                    pending_owner = t[i + 2].text;
                } else {
                    pending_owner = t[i + 1].text;
                }
                continue;
            }
            const std::string cur_owner = brace_owners.empty() ? std::string() : brace_owners.back();
            if (files[fi].is_csharp) {
                if (t[i].kind == TokKind::Ident && t[i].text == "const" && i + 1 < n &&
                    t[i + 1].kind == TokKind::Ident && (t[i + 1].text == "string" || t[i + 1].text == "String")) {
                    std::size_t k = i + 2;
                    while (k < n && t[k].kind == TokKind::Ident) {
                        const std::string& name = t[k].text;
                        ++counts[name];
                        if (k + 2 < n && t[k + 1].kind == TokKind::Punct && t[k + 1].text == "=" && t[k + 2].kind == TokKind::String &&
                            (k + 3 >= n || (t[k + 3].kind == TokKind::Punct && (t[k + 3].text == ";" || t[k + 3].text == ",")))) {
                            if (counts[name] == 1) {
                                values[name] = {t[k + 2].text, cur_owner};
                                locs[name] = {fi, k};
                            } else {
                                values.erase(name);
                            }
                            k += 3;
                            if (k < n && t[k].kind == TokKind::Punct && t[k].text == ",") { ++k; continue; }
                            break;
                        }
                        values.erase(name);
                        break;
                    }
                }
            } else if (t[i].kind == TokKind::Ident && t[i].text == "constexpr") {
                std::size_t k = i + 1;
                bool is_str_type = false;
                if (k + 2 < n && t[k].kind == TokKind::Ident && t[k].text == "const" && t[k + 1].kind == TokKind::Ident &&
                    t[k + 1].text == "char" && t[k + 2].kind == TokKind::Punct && t[k + 2].text == "*") {
                    is_str_type = true;
                    k += 3;
                } else if (k + 2 < n && t[k].kind == TokKind::Ident && t[k].text == "char" && t[k + 1].kind == TokKind::Ident &&
                           t[k + 1].text == "const" && t[k + 2].kind == TokKind::Punct && t[k + 2].text == "*") {
                    is_str_type = true;
                    k += 3;
                } else {
                    if (k + 2 < n && t[k].kind == TokKind::Ident && t[k].text == "std" &&
                        t[k + 1].kind == TokKind::Punct && t[k + 1].text == "::")
                        k += 2;
                    if (k < n && t[k].kind == TokKind::Ident && t[k].text == "string_view") {
                        is_str_type = true;
                        ++k;
                    }
                }
                if (is_str_type && k < n && t[k].kind == TokKind::Ident) {
                    const std::string& name = t[k].text;
                    ++counts[name];
                    if (k + 2 < n && t[k + 1].kind == TokKind::Punct && t[k + 1].text == "=" && t[k + 2].kind == TokKind::String &&
                        (k + 3 >= n || (t[k + 3].kind == TokKind::Punct && t[k + 3].text == ";"))) {
                        if (counts[name] == 1) {
                            values[name] = {t[k + 2].text, cur_owner};
                            locs[name] = {fi, k};
                        } else {
                            values.erase(name);
                        }
                    } else {
                        values.erase(name);
                    }
                }
            }
        }
    }

    for (auto it = values.begin(); it != values.end();) {
        if (counts[it->first] != 1) it = values.erase(it);
        else ++it;
    }
    if (values.empty()) return values;

    std::unordered_set<std::string> owners;
    for (const auto& [_, entry] : values) if (!entry.owner_type.empty()) owners.insert(entry.owner_type);
    std::unordered_set<std::string> shadowed_owners;

    for (std::size_t fi = 0; fi < files.size() && !values.empty(); ++fi) {
        const std::vector<Token>& t = files[fi].tokens;
        const std::size_t n = t.size();
        for (std::size_t k = 0; k < n && !values.empty(); ++k) {
            if (t[k].kind != TokKind::Ident) continue;
            if (const auto vit = values.find(t[k].text); vit != values.end()) {
                const auto loc = locs.at(t[k].text);
                if (!(loc.first == fi && loc.second == k) && is_ident_shadowed_or_written(t, k, false))
                    values.erase(vit);
            }
            if (owners.contains(t[k].text) && is_ident_shadowed_or_written(t, k, true))
                shadowed_owners.insert(t[k].text);
        }
    }
    for (auto& [_, entry] : values) {
        if (!entry.owner_type.empty() && shadowed_owners.contains(entry.owner_type))
            entry.owner_type.clear();
    }
    return values;
}

void scan_source_file(const ScannedFile& file, const std::unordered_map<std::string, UniqueConst>& unique_consts,
                      const assets::Database& db, TexturesByPathScan& out) {
    if (!out.decided) return;
    const std::string& rel_path = file.rel;
    const bool is_csharp = file.is_csharp;
    const std::vector<Token>& t = file.tokens;
    const std::size_t n = t.size();

    bool file_mentions_tex_type = false;
    bool file_mentions_image = false;
    bool file_mentions_sprite = false;
    bool file_mentions_light = false;
    for (const Token& tok : t) {
        if (tok.kind == TokKind::Ident) {
            if (tok.text == "Texture" || tok.text == "RuntimeTexture") file_mentions_tex_type = true;
            else if (tok.text == "Image") file_mentions_image = true;
            else if (tok.text == "Sprite") file_mentions_sprite = true;
            else if (tok.text == "Light") file_mentions_light = true;
        }
    }

    auto note_literal = [&](const std::string& asset_path, std::size_t line, const std::string& desc) {
        if (!asset_path.empty() && !out.literal_textures.contains(asset_path))
            out.literal_textures.emplace(asset_path, rel_path + ":" + std::to_string(line) + " (" + desc + ")");
    };
    auto note_undecided = [&](std::size_t line, const std::string& desc) {
        if (out.decided) {
            out.decided = false;
            out.finding = "not decided: " + rel_path + ":" + std::to_string(line) + " (" + desc + ")";
        }
    };

    // Only a string literal at the call itself, or a project-wide unique const string (qualified only by its declaring type).
    auto extract_literal_or_const = [&](std::size_t b, std::size_t e) -> std::optional<std::string> {
        if (b >= e) return std::nullopt;
        if (b + 1 == e) {
            if (t[b].kind == TokKind::String) return t[b].text;
            if (t[b].kind == TokKind::Ident) {
                if (const auto it = unique_consts.find(t[b].text); it != unique_consts.end()) return it->second.value;
            }
            return std::nullopt;
        }
        if (e >= b + 3 && t[b].kind == TokKind::Ident && t[e - 1].kind == TokKind::Ident) {
            bool qualified = true;
            for (std::size_t k = b; k < e; ++k) {
                const bool expect_ident = ((k - b) % 2) == 0;
                if (expect_ident ? (t[k].kind != TokKind::Ident) : !is_member_op(t[k])) { qualified = false; break; }
            }
            if (qualified) {
                if (const auto it = unique_consts.find(t[e - 1].text);
                    it != unique_consts.end() && !it->second.owner_type.empty() && t[e - 3].text == it->second.owner_type)
                    return it->second.value;
            }
        }
        return std::nullopt;
    };

    // Decided only with Assets.Find*(<literal or unique const>), hex AssetRef, or C++ asset_find directly inside the call.
    // Returns 1 for a texture, 2 for a known non-texture, 0 for doubt.
    auto resolve_asset_expr = [&](std::size_t b, std::size_t e, std::string& out_path) -> int {
        if (b >= e) return 0;
        if (e >= b + 2 && is_member_op(t[e - 2]) && t[e - 1].kind == TokKind::Ident && t[e - 1].text == "id") e -= 2;
        if (b + 2 < e && t[b].kind == TokKind::Ident && t[b].text == "Jage" && is_member_op(t[b + 1])) b += 2;
        if (b + 5 <= e && t[b].kind == TokKind::Ident && t[b].text == "Assets" && is_member_op(t[b + 1]) &&
            t[b + 2].kind == TokKind::Ident && t[b + 3].kind == TokKind::Punct && t[b + 3].text == "(") {
            std::string_view kind;
            const std::size_t close = match_close(t, b + 3, "(", ")");
            if (is_find_method(t[b + 2].text, kind) && close + 1 == e) {
                const auto args = split_args(t, b + 3, close);
                if (args.size() == 1) {
                    if (const auto lit = extract_literal_or_const(args[0].first, args[0].second)) {
                        bool non_tex = false;
                        const std::string p = resolve_texture_literal(db, kind, *lit, non_tex);
                        if (!p.empty()) { out_path = p; return 1; }
                        if (non_tex) return 2;
                    }
                }
            }
            return 0;
        }
        if (b + 3 < e && t[b].kind == TokKind::Ident && t[b].text == "new" &&
            t[b + 1].kind == TokKind::Ident && t[b + 1].text == "AssetRef" &&
            t[b + 2].kind == TokKind::Punct && t[b + 2].text == "{") {
            const std::size_t close = match_close(t, b + 2, "{", "}");
            if (close + 1 == e && b + 6 == close && t[b + 3].kind == TokKind::Ident && t[b + 3].text == "id" &&
                t[b + 4].kind == TokKind::Punct && t[b + 4].text == "=" && t[b + 5].kind == TokKind::Number) {
                assets::AssetId aid;
                if (parse_hex_number_id(t[b + 5].text, aid)) {
                    bool non_tex = false;
                    const std::string p = resolve_texture_literal(db, "id", aid.str(), non_tex);
                    if (!p.empty()) { out_path = p; return 1; }
                    if (non_tex) return 2;
                }
            }
            return 0;
        }
        if (!is_csharp && b + 3 <= e && t[b].kind == TokKind::Ident && t[b].text == "asset_find" &&
            t[b + 1].kind == TokKind::Punct && t[b + 1].text == "(") {
            const std::size_t close = match_close(t, b + 1, "(", ")");
            if (close + 1 == e) {
                const auto args = split_args(t, b + 1, close);
                if (!args.empty()) {
                    std::string_view kind = "path";
                    if (args.size() >= 3 && args[2].first < args[2].second) {
                        const std::string& by = t[args[2].first].text;
                        if (by == "JAGE_ASSET_BY_ID" || by == "0") kind = "id";
                        else if (by == "JAGE_ASSET_BY_LEGACY" || by == "1") kind = "legacy";
                        else if (by == "JAGE_ASSET_BY_RESOURCE" || by == "2") kind = "resource";
                    }
                    if (const auto lit = extract_literal_or_const(args[0].first, args[0].second)) {
                        bool non_tex = false;
                        const std::string p = resolve_texture_literal(db, kind, *lit, non_tex);
                        if (!p.empty()) { out_path = p; return 1; }
                        if (non_tex) return 2;
                    }
                }
            }
            return 0;
        }
        return 0;
    };

    std::unordered_set<std::size_t> handled_find_calls;

    for (std::size_t i = 0; i < n && out.decided; ++i) {
        // Direct assignment of Assets.Find* into a known non-texture field (e.g. renderer.material = Assets.FindPath(name)).
        if (t[i].kind == TokKind::Ident && i >= 1 && is_member_op(t[i - 1]) && is_non_texture_field(t[i].text) &&
            i + 5 < n && t[i + 1].kind == TokKind::Punct && t[i + 1].text == "=") {
            std::size_t rhs = i + 2;
            if (rhs + 2 < n && t[rhs].kind == TokKind::Ident && t[rhs].text == "Jage" && is_member_op(t[rhs + 1])) rhs += 2;
            if (rhs + 3 < n && t[rhs].kind == TokKind::Ident && t[rhs].text == "Assets" && is_member_op(t[rhs + 1]) &&
                t[rhs + 2].kind == TokKind::Ident && t[rhs + 3].kind == TokKind::Punct && t[rhs + 3].text == "(") {
                std::string_view kind;
                if (is_find_method(t[rhs + 2].text, kind)) handled_find_calls.insert(rhs);
            }
            continue;
        }

        if (t[i].kind == TokKind::Ident && i + 3 < n && is_member_op(t[i + 1]) && t[i + 2].kind == TokKind::Ident &&
            t[i + 3].kind == TokKind::Punct && (t[i + 3].text == "(" || t[i + 3].text == "<")) {
            std::size_t open = i + 3;
            if (t[open].text == "<") {
                const std::size_t gt = match_close(t, open, "<", ">");
                if (gt + 1 < n && t[gt + 1].kind == TokKind::Punct && t[gt + 1].text == "(") open = gt + 1;
                else continue;
            }
            const std::string& owner = t[i].text;
            const std::string& method = t[i + 2].text;
            const std::size_t close = match_close(t, open, "(", ")");
            if (close >= n) continue;
            const auto args = split_args(t, open, close);

            if (is_known_non_texture_consumer(owner, method)) {
                for (const auto& [ab, ae] : args) {
                    std::size_t k = ab;
                    if (k + 2 < ae && t[k].kind == TokKind::Ident && t[k].text == "Jage" && is_member_op(t[k + 1])) k += 2;
                    if (k + 3 < ae && t[k].kind == TokKind::Ident && t[k].text == "Assets" && is_member_op(t[k + 1]) &&
                        t[k + 2].kind == TokKind::Ident && t[k + 3].kind == TokKind::Punct && t[k + 3].text == "(") {
                        std::string_view fk;
                        if (is_find_method(t[k + 2].text, fk) && match_close(t, k + 3, "(", ")") + 1 == ae)
                            handled_find_calls.insert(k);
                    }
                }
                continue;
            }

            if ((owner == "Texture" && (method == "FromAsset" || method == "Of")) ||
                (owner == "RuntimeTexture" && method == "FromAsset")) {
                for (std::size_t k = open + 1; k < close; ++k)
                    if (t[k].kind == TokKind::Ident && t[k].text == "Assets" && k + 2 < close && is_member_op(t[k + 1]))
                        handled_find_calls.insert(k);
                std::string path;
                const int r = !args.empty() ? resolve_asset_expr(args[0].first, args[0].second, path) : 2;
                if (r == 1) note_literal(path, t[i].line, owner + "." + method);
                else if (r == 0) note_undecided(t[i].line, owner + "." + method);
                continue;
            }

            if (owner == "ParticleGraph" && method == "SetTexture") {
                for (std::size_t k = open + 1; k < close; ++k)
                    if (t[k].kind == TokKind::Ident && t[k].text == "Assets" && k + 2 < close && is_member_op(t[k + 1]))
                        handled_find_calls.insert(k);
                if (args.size() >= 4) {
                    std::string path;
                    const int r = resolve_asset_expr(args[3].first, args[3].second, path);
                    if (r == 1) note_literal(path, t[i].line, "ParticleGraph.SetTexture");
                    else if (r == 0) note_undecided(t[i].line, "ParticleGraph.SetTexture");
                }
                continue;
            }

            if (method == "material_set_texture" || method == "render_set_global_texture" || method == "renderer_property_block_set" ||
                method == "texture_blit" || method == "texture_blit_material" || method == "texture_draw" || method == "sprite_create" ||
                method == "texture_info" || method == "texture_set_sampler") {
                if (method == "renderer_property_block_set") {
                    if (args.size() >= 7) {
                        const std::size_t kb = args[2].first, ke = args[2].second;
                        const bool non_tex_kind = kb + 1 == ke &&
                            (t[kb].text == "0" || t[kb].text == "1" || t[kb].text == "2" ||
                             t[kb].text == "JAGE_MATERIAL_FLOAT" || t[kb].text == "JAGE_MATERIAL_COLOR" || t[kb].text == "JAGE_MATERIAL_VECTOR");
                        if (!non_tex_kind) {
                            std::string path;
                            const int r = resolve_asset_expr(args[6].first, args[6].second, path);
                            if (r == 1) note_literal(path, t[i].line, method);
                            else if (r == 0) note_undecided(t[i].line, method);
                        }
                    }
                    continue;
                }
                const std::size_t tex_arg = (method == "material_set_texture" || method == "render_set_global_texture") ? 3u : 0u;
                if (tex_arg < args.size()) {
                    std::string path;
                    const int r = resolve_asset_expr(args[tex_arg].first, args[tex_arg].second, path);
                    if (r == 1) note_literal(path, t[i].line, method);
                    else if (r == 0) note_undecided(t[i].line, method);
                }
                continue;
            }
        }

        if (t[i].kind == TokKind::Ident && t[i].text == "bind_texture_asset" && i + 1 < n && t[i + 1].kind == TokKind::Punct && t[i + 1].text == "(") {
            const std::size_t close = match_close(t, i + 1, "(", ")");
            if (close < n) {
                const auto args = split_args(t, i + 1, close);
                std::string path;
                const int r = args.size() >= 3 ? resolve_asset_expr(args[2].first, args[2].second, path) : 0;
                if (r == 1) note_literal(path, t[i].line, "bind_texture_asset");
                else if (r == 0) note_undecided(t[i].line, "bind_texture_asset");
            }
            continue;
        }

        if (is_csharp && file_mentions_image && t[i].kind == TokKind::Ident && t[i].text == "Source" && i + 2 < n &&
            t[i + 1].kind == TokKind::Punct && t[i + 1].text == "=") {
            std::size_t end = i + 2;
            while (end < n && !(t[end].kind == TokKind::Punct && (t[end].text == ";" || t[end].text == "," || t[end].text == "}"))) ++end;
            if (const auto lit = extract_literal_or_const(i + 2, end)) {
                if (lit->starts_with("asset:")) {
                    bool non_tex = false;
                    const std::string p = resolve_texture_literal(db, "path", lit->substr(6), non_tex);
                    if (!p.empty()) note_literal(p, t[i].line, "Image.Source = \"" + *lit + "\"");
                    else if (!non_tex) note_undecided(t[i].line, "Image.Source = \"" + *lit + "\"");
                }
            } else if (!(i + 3 == end && t[i + 2].kind == TokKind::Ident && (t[i + 2].text == "null" || t[i + 2].text == "string"))) {
                note_undecided(t[i].line, "Image.Source");
            }
            continue;
        }

        if (is_csharp && file_mentions_sprite && is_member_op(t[i]) && i + 1 < n && t[i + 1].kind == TokKind::Ident && t[i + 1].text == "Texture") {
            const bool is_assign_lhs = i + 2 < n && t[i + 2].kind == TokKind::Punct && t[i + 2].text == "=";
            const bool is_type_prefix = i >= 1 && t[i - 1].kind == TokKind::Ident && (t[i - 1].text == "Rendering" || t[i - 1].text == "Jage");
            if (!is_assign_lhs && !is_type_prefix) note_undecided(t[i + 1].line, "Sprite.Texture");
            continue;
        }

        if (is_csharp && file_mentions_light && is_member_op(t[i]) && i + 1 < n && t[i + 1].kind == TokKind::Ident && t[i + 1].text == "Cookie") {
            const bool is_assign_lhs = i + 2 < n && t[i + 2].kind == TokKind::Punct && t[i + 2].text == "=";
            if (!is_assign_lhs) note_undecided(t[i + 1].line, "Light.Cookie");
            continue;
        }

        if (is_csharp && file_mentions_tex_type && t[i].kind == TokKind::Ident && t[i].text == "Assets" &&
            i + 2 < n && is_member_op(t[i + 1]) && t[i + 2].kind == TokKind::Ident && t[i + 2].text == "Load") {
            note_undecided(t[i].line, "Assets.Load with Texture");
            continue;
        }

        if (is_csharp && file_mentions_tex_type && t[i].kind == TokKind::Ident && t[i].text == "JsonSerializer" &&
            i + 2 < n && is_member_op(t[i + 1]) && t[i + 2].kind == TokKind::Ident && t[i + 2].text == "Deserialize") {
            note_undecided(t[i].line, "JsonSerializer.Deserialize with Texture");
            continue;
        }

        if (t[i].kind == TokKind::Ident && t[i].text == "Assets" && !handled_find_calls.contains(i) && i + 3 < n &&
            is_member_op(t[i + 1]) && t[i + 2].kind == TokKind::Ident && t[i + 3].kind == TokKind::Punct && t[i + 3].text == "(") {
            std::string_view kind;
            const std::size_t close = match_close(t, i + 3, "(", ")");
            if (is_find_method(t[i + 2].text, kind) && close < n) {
                const auto args = split_args(t, i + 3, close);
                if (!args.empty()) {
                    if (const auto lit = extract_literal_or_const(args[0].first, args[0].second)) {
                        bool non_tex = false;
                        const std::string p = resolve_texture_literal(db, kind, *lit, non_tex);
                        if (!p.empty()) note_literal(p, t[i].line, "Assets." + t[i + 2].text + "(\"" + *lit + "\")");
                        else if (!non_tex) note_undecided(t[i].line, "Assets." + t[i + 2].text + "(\"" + *lit + "\")");
                    } else {
                        note_undecided(t[i].line, "Assets." + t[i + 2].text);
                    }
                }
            }
            continue;
        }
    }
}

bool is_path_under_root(const std::string& path, const std::string& root) {
    if (root.empty() || path.empty()) return false;
    const std::string r = platform::normalize(root);
    const std::string p = platform::normalize(path);
    if (p == r) return true;
    return p.starts_with(r.ends_with("/") ? r : r + "/");
}

bool is_inside_any_root(const std::string& path, const std::vector<std::string>& roots) {
    for (const std::string& r : roots) if (is_path_under_root(path, r)) return true;
    return false;
}

bool is_in_skipped_folder(const std::string& path, const std::vector<std::string>& roots) {
    const std::string p = platform::normalize(path);
    for (const std::string& root : roots) {
        const std::string r = platform::normalize(root);
        const std::string prefix = r.ends_with("/") ? r : r + "/";
        if (!p.starts_with(prefix)) continue;
        const std::string_view rel = std::string_view(p).substr(prefix.size());
        std::size_t start = 0;
        bool first = true;
        while (start < rel.size()) {
            const std::size_t slash = rel.find('/', start);
            if (slash == std::string_view::npos) break;  // file name segment
            const std::string_view seg = rel.substr(start, slash - start);
            if (seg.starts_with(".") || seg == "bin" || seg == "obj") return true;
            if (first && (seg == "cache" || seg == "builds")) return true;
            first = false;
            start = slash + 1;
        }
        return false;
    }
    return false;
}

std::string canonical_or_resolved(const std::string& path) {
    const std::string c = platform::canonical_path(path);
    if (!c.empty()) return platform::normalize(c);
    const std::string n = platform::normalize_as_used(path);
    const std::string_view parent = platform::parent_path(n);
    if (parent.empty()) return n;
    const std::string pc = platform::canonical_path(std::string(parent));
    return pc.empty() ? n : platform::normalize(platform::join(pc, platform::file_name(n)));
}

bool iequals_ascii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const char ca = a[i] >= 'A' && a[i] <= 'Z' ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        const char cb = b[i] >= 'A' && b[i] <= 'Z' ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
        if (ca != cb) return false;
    }
    return true;
}

std::vector<std::string> split_msbuild_items(std::string_view val) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < val.size()) {
        const std::size_t semi = std::min(val.find(';', at), val.size());
        std::string_view part = val.substr(at, semi - at);
        while (!part.empty() && (part.front() == ' ' || part.front() == '\t' || part.front() == '\r' || part.front() == '\n')) part.remove_prefix(1);
        while (!part.empty() && (part.back() == ' ' || part.back() == '\t' || part.back() == '\r' || part.back() == '\n')) part.remove_suffix(1);
        if (!part.empty()) out.emplace_back(part);
        at = semi + 1;
    }
    return out;
}

bool resolve_msbuild_path(const std::string& raw, const std::string& base_dir, const std::string& file_dir,
                          const std::string& project_dir, std::string& resolved_out, bool& is_engine) {
    std::string v = raw;
    std::replace(v.begin(), v.end(), '\\', '/');
    is_engine = v.starts_with("$(JageCSharpDir)") || v.starts_with("$(JageGeneratedDir)");
    if (is_engine) return true;
    std::string effective_base = base_dir;
    if (v.starts_with("$(JagePackagesDir)")) {
        v = platform::join(assets::installed_packages_directory(), v.substr(std::string_view("$(JagePackagesDir)").size()));
    } else if (v.starts_with("$(MSBuildThisFileDirectory)")) {
        v = v.substr(std::string_view("$(MSBuildThisFileDirectory)").size());
        effective_base = file_dir;
    } else if (v.starts_with("$(MSBuildProjectDirectory)/")) {
        v = v.substr(std::string_view("$(MSBuildProjectDirectory)/").size());
        effective_base = project_dir;
    } else if (v.starts_with("$(MSBuildProjectDirectory)")) {
        v = v.substr(std::string_view("$(MSBuildProjectDirectory)").size());
        effective_base = project_dir;
    }
    if (v.find("$(") != std::string::npos || v.find("@(") != std::string::npos || v.find("%(") != std::string::npos ||
        v.find('*') != std::string::npos || v.find('?') != std::string::npos)
        return false;
    const bool rooted = v.starts_with("/") || (v.size() > 1 && v[1] == ':');
    resolved_out = canonical_or_resolved(rooted ? v : platform::join(effective_base, v));
    return true;
}

void scan_msbuild_file(const std::string& full_path, const std::string& rel_path, const std::string& project_dir,
                       const std::string& root_canon, const std::vector<std::string>& scanned_roots,
                       std::set<std::string, std::less<>>& seen_msbuild, TexturesByPathScan& out) {
    if (!out.decided) return;
    const std::string canon = canonical_or_resolved(full_path);
    const std::string proj_canon = canonical_or_resolved(project_dir);
    if (!seen_msbuild.insert(canon + "|" + proj_canon).second) return;
    std::string raw_text;
    if (!platform::read_text(full_path, raw_text)) {
        out.decided = false;
        out.finding = "not decided: could not read " + rel_path;
        return;
    }
    std::vector<scripting::ProjectXmlEvent> events;
    std::string xml_why;
    if (!scripting::read_project_xml(raw_text, events, xml_why)) {
        out.decided = false;
        out.finding = "not decided: " + rel_path + " has XML the scan could not read (" + xml_why + ")";
        return;
    }
    const std::string file_dir(platform::parent_path(canon));
    const std::string engine_props = platform::normalize(platform::join(root_canon, "cache/code/Jage.Engine.props"));
    auto fail = [&](std::string reason) {
        if (out.decided) {
            out.decided = false;
            out.finding = "not decided: " + rel_path + " " + std::move(reason);
        }
    };

    std::vector<std::string> xml_stack;
    for (std::size_t k = 0; k < events.size() && out.decided; ++k) {
        const scripting::ProjectXmlEvent& e = events[k];
        if (e.kind == scripting::ProjectXmlEvent::Kind::End) {
            if (!xml_stack.empty()) xml_stack.pop_back();
            continue;
        }
        if (e.kind != scripting::ProjectXmlEvent::Kind::Start) continue;
        const bool direct_in_target = !xml_stack.empty() && iequals_ascii(xml_stack.back(), "Target");
        if (!e.self_closing) xml_stack.push_back(e.name);

        if (iequals_ascii(e.name, "UsingTask")) {
            fail("defines custom build step UsingTask");
            return;
        }
        if (direct_in_target && !iequals_ascii(e.name, "ItemGroup") && !iequals_ascii(e.name, "PropertyGroup")) {
            fail("runs build task " + e.name + " inside Target");
            return;
        }
        if (iequals_ascii(e.name, "Analyzer")) {
            for (const char* attr : {"Include", "Update"}) {
                const std::string* val = e.attribute_ci(attr);
                if (val == nullptr) continue;
                for (const std::string& item : split_msbuild_items(*val)) {
                    if (item.starts_with("$(JageCSharpDir)") || item.starts_with("Jage.")) continue;
                    fail("loads external analyzer " + item);
                    return;
                }
            }
            continue;
        }
        if (iequals_ascii(e.name, "Reference")) {
            if (const std::string* hp = e.attribute_ci("HintPath"); hp != nullptr) {
                for (const std::string& item : split_msbuild_items(*hp)) {
                    if (item.starts_with("$(JageCSharpDir)")) continue;
                    fail("references external assembly " + item + " without source");
                    return;
                }
            }
            const std::string* inc = e.attribute_ci("Include");
            if (inc == nullptr) {
                fail("references an external assembly without source");
                return;
            }
            for (const std::string& item : split_msbuild_items(*inc)) {
                if (item.starts_with("Jage.")) continue;
                std::string norm = item;
                std::replace(norm.begin(), norm.end(), '\\', '/');
                if (norm.find('/') == std::string::npos && norm.find('.') == std::string::npos) continue;
                fail("references external assembly " + item + " without source");
                return;
            }
            continue;
        }
        if (iequals_ascii(e.name, "HintPath")) {
            if (e.self_closing) continue;
            std::string inner;
            for (std::size_t m = k + 1; m < events.size() && events[m].kind == scripting::ProjectXmlEvent::Kind::Text; ++m)
                inner += events[m].text;
            for (const std::string& item : split_msbuild_items(inner)) {
                if (item.starts_with("$(JageCSharpDir)")) continue;
                fail("references external assembly " + item + " without source");
                return;
            }
            continue;
        }
        if (iequals_ascii(e.name, "PackageReference")) {
            for (const char* attr : {"Include", "Update"}) {
                const std::string* val = e.attribute_ci(attr);
                if (val == nullptr) continue;
                for (const std::string& item : split_msbuild_items(*val)) {
                    if (item.starts_with("Jage.") || item.starts_with("Microsoft.") || item.starts_with("System.")) continue;
                    fail("references external package " + item + " without source");
                    return;
                }
            }
            continue;
        }
        if (iequals_ascii(e.name, "ProjectReference")) {
            for (const char* attr : {"Include", "Update"}) {
                const std::string* val = e.attribute_ci(attr);
                if (val == nullptr) continue;
                for (const std::string& item : split_msbuild_items(*val)) {
                    std::string resolved;
                    bool is_engine = false;
                    if (!resolve_msbuild_path(item, proj_canon, file_dir, proj_canon, resolved, is_engine)) {
                        fail("references project " + item + " through an MSBuild property or wildcard");
                        return;
                    }
                    if (is_engine) continue;
                    if (!is_inside_any_root(resolved, scanned_roots) || is_in_skipped_folder(resolved, scanned_roots) || !platform::exists(resolved)) {
                        fail("references external project " + item);
                        return;
                    }
                }
            }
            continue;
        }
        if (iequals_ascii(e.name, "Compile")) {
            for (const char* attr : {"Include", "Update"}) {
                const std::string* val = e.attribute_ci(attr);
                if (val == nullptr) continue;
                for (const std::string& item : split_msbuild_items(*val)) {
                    std::string resolved;
                    bool is_engine = false;
                    if (!resolve_msbuild_path(item, proj_canon, file_dir, proj_canon, resolved, is_engine)) {
                        fail("compiles source " + item + " through an MSBuild property or wildcard");
                        return;
                    }
                    if (is_engine) continue;
                    if (!is_inside_any_root(resolved, scanned_roots) || is_in_skipped_folder(resolved, scanned_roots)) {
                        fail("compiles external or skipped source " + item);
                        return;
                    }
                }
            }
            continue;
        }
        if (iequals_ascii(e.name, "Import")) {
            const std::string* proj = e.attribute_ci("Project");
            if (proj == nullptr || *proj == "Sdk.props" || *proj == "Sdk.targets") continue;
            std::string resolved;
            bool is_engine = false;
            if (!resolve_msbuild_path(*proj, file_dir, file_dir, proj_canon, resolved, is_engine)) {
                fail("imports " + *proj + " through an MSBuild property or wildcard");
                return;
            }
            if (is_engine || resolved == engine_props) continue;
            // In-repo fixtures import the engine's own csharp/Directory.Build.props beside Jage.Game.targets.
            if (platform::exists(resolved) && platform::exists(platform::join(std::string(platform::parent_path(resolved)), "Jage.Game.targets")))
                continue;
            if (is_inside_any_root(resolved, scanned_roots) && !is_in_skipped_folder(resolved, scanned_roots)) {
                if (platform::exists(resolved)) scan_msbuild_file(resolved, *proj, proj_canon, root_canon, scanned_roots, seen_msbuild, out);
                continue;
            }
            fail("imports external build file " + *proj);
            return;
        }
    }
}

void scan_msbuild_above(const std::string& project_dir, const std::string& root_canon,
                        const std::vector<std::string>& scanned_roots, std::set<std::string, std::less<>>& seen_msbuild,
                        TexturesByPathScan& out) {
    for (const std::string& above : scripting::msbuild_files_above(project_dir)) {
        if (!out.decided) return;
        const std::string dir(platform::parent_path(above));
        if (platform::exists(platform::join(dir, "Jage.Game.targets"))) continue;
        if (iequals_ascii(platform::file_name(above), "Directory.Build.rsp")) {
            out.decided = false;
            out.finding = "not decided: MSBuild response file " + above;
            return;
        }
        scan_msbuild_file(above, above, project_dir, root_canon, scanned_roots, seen_msbuild, out);
    }
}

bool output_folder_at_root(std::string_view name, const std::string& path, bool at_root) {
    if (name == "bin" || name == "obj") return true;
    if (at_root && (name == "cache" || name == "builds")) return true;
    return platform::exists(platform::join(path, "runtime.json")) || platform::exists(platform::join(path, "manifest.sig"));
}

void collect_sources(const std::string& root_base, const std::string& folder, const scene::LeftOutFiles& left_out,
                     const std::string& root_canon, const std::vector<std::string>& scanned_roots,
                     std::set<std::string, std::less<>>& seen_files, std::set<std::string, std::less<>>& seen_msbuild,
                     std::vector<ScannedFile>& files, TexturesByPathScan& out, bool at_root, int depth) {
    if (!out.decided) return;
    if (depth > 32) { out.decided = false; out.finding = "not decided: folder deeper than 32 levels: " + folder; return; }
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(folder, entries)) { out.decided = false; out.finding = "not decided: could not list " + folder; return; }
    std::sort(entries.begin(), entries.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
    for (const platform::FileInfo& e : entries) {
        if (!out.decided) return;
        const std::string full = platform::join(folder, e.name);
        if (e.directory && (e.name.starts_with(".") || output_folder_at_root(e.name, full, at_root))) continue;
        std::string rel = full;
        if (rel.starts_with(root_base + "/")) rel.erase(0, root_base.size() + 1);
        if (left_out.has(e.directory ? rel + "/" : rel)) continue;
        if (e.link) { out.decided = false; out.finding = "not decided: symlink " + rel; return; }
        if (e.directory) {
            collect_sources(root_base, full, left_out, root_canon, scanned_roots, seen_files, seen_msbuild, files, out, false, depth + 1);
            continue;
        }
        const bool is_cs = e.name.ends_with(".cs");
        const bool is_cpp = e.name.ends_with(".cpp") || e.name.ends_with(".cc") || e.name.ends_with(".hpp") || e.name.ends_with(".h");
        const bool is_csproj = e.name.ends_with(".csproj");
        const bool is_msbuild = is_csproj || e.name.ends_with(".props") || e.name.ends_with(".targets");
        const bool is_rsp = iequals_ascii(e.name, "Directory.Build.rsp");
        const bool is_lua = e.name.ends_with(".lua");
        if (!is_cs && !is_cpp && !is_msbuild && !is_rsp && !is_lua) continue;
        if (is_rsp) {
            out.decided = false;
            out.finding = "not decided: MSBuild response file " + rel;
            return;
        }
        if (is_msbuild) {
            const std::string dir(platform::parent_path(full));
            scan_msbuild_file(full, rel, dir, root_canon, scanned_roots, seen_msbuild, out);
            if (is_csproj) scan_msbuild_above(dir, root_canon, scanned_roots, seen_msbuild, out);
            continue;
        }
        const std::string canon = platform::canonical_path(full);
        if (!seen_files.insert(canon.empty() ? full : canon).second) continue;
        if (is_lua) {
            out.decided = false;
            out.finding = "not decided: Lua script " + rel;
            return;
        }
        std::string text;
        if (!platform::read_text(full, text)) { out.decided = false; out.finding = "not decided: could not read " + rel; return; }
        files.push_back({rel, is_cs, tokenize(text, is_cs)});
    }
}

}  // namespace

std::string_view textures_by_path_mode_name(TexturesByPathMode mode) noexcept {
    switch (mode) {
        case TexturesByPathMode::Auto: return "auto";
        case TexturesByPathMode::All: return "all";
        case TexturesByPathMode::None: return "none";
        case TexturesByPathMode::Folders: return "folders";
    }
    return "auto";
}

bool parse_textures_by_path_value(const Value& value, TexturesByPathPolicy& out, std::string& error) {
    out = TexturesByPathPolicy{};
    if (value.type() == Type::String) {
        const std::string& s = value.as_string();
        if (s == "auto") { out.mode = TexturesByPathMode::Auto; return true; }
        if (s == "all") { out.mode = TexturesByPathMode::All; return true; }
        if (s == "none") { out.mode = TexturesByPathMode::None; return true; }
        error = "build.textures_by_path must be \"auto\", \"all\", \"none\", or a non-empty array of folder prefixes below assets/";
        return false;
    }
    if (value.type() == Type::Array) {
        if (value.as_array().empty()) {
            error = "build.textures_by_path array must not be empty (use \"none\" for no by-path textures)";
            return false;
        }
        out.mode = TexturesByPathMode::Folders;
        std::set<std::string, std::less<>> uniq;
        for (const Value& entry : value.as_array()) {
            if (entry.type() != Type::String || entry.as_string().empty()) {
                error = "build.textures_by_path entries must be non-empty folder prefix strings";
                return false;
            }
            std::string why;
            const std::string norm = normalize_folder_prefix(entry.as_string(), why);
            if (norm.empty()) { error = "build.textures_by_path: " + why; return false; }
            uniq.insert(norm);
        }
        out.folders.assign(uniq.begin(), uniq.end());
        return true;
    }
    error = "build.textures_by_path must be \"auto\", \"all\", \"none\", or a non-empty array of folder prefixes below assets/";
    return false;
}

bool parse_textures_by_path_setting(const Value& settings, bool& present, TexturesByPathPolicy& out, std::string& error) {
    present = false;
    if (settings.type() != Type::Object) return true;
    const Value* b = settings.find("build");
    if (b == nullptr || b->type() != Type::Object) return true;
    const Value* t = b->find("textures_by_path");
    if (t == nullptr) return true;
    present = true;
    return parse_textures_by_path_value(*t, out, error);
}

bool parse_textures_by_path_cli(std::string_view arg, TexturesByPathPolicy& out, std::string& error) {
    out = TexturesByPathPolicy{};
    if (arg == "auto") { out.mode = TexturesByPathMode::Auto; return true; }
    if (arg == "all") { out.mode = TexturesByPathMode::All; return true; }
    if (arg == "none") { out.mode = TexturesByPathMode::None; return true; }
    if (arg.starts_with("folders:")) arg.remove_prefix(8);
    if (arg.empty()) {
        error = "--textures-by-path takes auto, all, none, or comma-separated folder prefixes below assets/";
        return false;
    }
    out.mode = TexturesByPathMode::Folders;
    std::set<std::string, std::less<>> uniq;
    std::size_t pos = 0;
    while (pos <= arg.size()) {
        const std::size_t comma = arg.find(',', pos);
        const std::string_view part = comma == std::string_view::npos ? arg.substr(pos) : arg.substr(pos, comma - pos);
        std::string why;
        const std::string norm = normalize_folder_prefix(part, why);
        if (norm.empty()) { error = "--textures-by-path: " + why; return false; }
        uniq.insert(norm);
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    out.folders.assign(uniq.begin(), uniq.end());
    return true;
}

bool resolve_textures_by_path_policy(const scene::Project& project, std::string_view build_profile,
                                     const std::optional<std::string>& cli_override,
                                     TexturesByPathPolicy& out, std::string& source_label, std::string& error) {
    out = TexturesByPathPolicy{};
    source_label = "default (auto)";
    bool present = false;
    if (!parse_textures_by_path_setting(project.settings(), present, out, error)) return false;
    if (present) source_label = "settings.build.textures_by_path";
    for (const scene::Profile& pr : project.profiles()) {
        if (pr.name != build_profile) continue;
        bool prof_present = false;
        TexturesByPathPolicy prof_policy;
        if (!parse_textures_by_path_setting(pr.settings, prof_present, prof_policy, error)) return false;
        if (prof_present) {
            out = std::move(prof_policy);
            source_label = "profile " + pr.name + " build.textures_by_path";
        }
    }
    if (cli_override.has_value() && !cli_override->empty()) {
        if (!parse_textures_by_path_cli(*cli_override, out, error)) return false;
        source_label = "CLI --textures-by-path";
    }
    return true;
}

Value textures_by_path_json_value(const TexturesByPathPolicy& policy) {
    if (policy.mode == TexturesByPathMode::Folders) {
        Array arr;
        for (const std::string& f : policy.folders) arr.emplace_back(f);
        return Value(std::move(arr));
    }
    return Value(std::string(textures_by_path_mode_name(policy.mode)));
}

bool set_textures_by_path_setting(scene::Project& project, std::string_view profile_name, const Value& value, std::string& error) {
    Value normalized;
    const bool clear = value.is_null() || (value.type() == Type::String && value.as_string().empty());
    if (!clear) {
        TexturesByPathPolicy parsed;
        if (!parse_textures_by_path_value(value, parsed, error)) return false;
        normalized = textures_by_path_json_value(parsed);
    }
    auto apply = [&](Value& settings) {
        if (settings.type() != Type::Object) settings = Value(Object{});
        Value* b = settings.find("build");
        if (clear) {
            if (b != nullptr && b->type() == Type::Object) {
                b->erase("textures_by_path");
                if (b->as_object().empty()) settings.erase("build");
            }
            return;
        }
        if (b == nullptr || b->type() != Type::Object) {
            settings.set("build", Value(Object{}));
            b = settings.find("build");
        }
        b->set("textures_by_path", std::move(normalized));
    };
    if (profile_name.empty()) {
        apply(project.settings());
        return true;
    }
    for (scene::Profile& pr : project.profiles()) {
        if (pr.name == profile_name) {
            apply(pr.settings);
            return true;
        }
    }
    if (clear) return true;
    scene::Profile added;
    added.name = std::string(profile_name);
    added.settings = Value(Object{});
    apply(added.settings);
    project.profiles().push_back(std::move(added));
    return true;
}

bool textures_by_path_folder_match(const TexturesByPathPolicy& policy, std::string_view asset_path, std::string& matched_folder) {
    for (const std::string& f : policy.folders) {
        if (asset_path == f || asset_path.starts_with(f + "/")) {
            matched_folder = f;
            return true;
        }
    }
    return false;
}

TexturesByPathScan scan_textures_by_path(const std::string& root, const scene::Project& project, const assets::Database& db,
                                         const scene::LeftOutFiles& left_out, std::span<const std::string> extra_assemblies,
                                         std::span<const std::string> extra_modules) {
    TexturesByPathScan out;
    if (const Value* pl = project.settings().type() == Type::Object ? project.settings().find("player") : nullptr; pl != nullptr && pl->type() == Type::Object) {
        for (const char* key : {"modules", "assemblies"}) {
            if (const Value* list = pl->find(key); list != nullptr && list->type() == Type::Array && !list->as_array().empty()) {
                out.decided = false;
                out.finding = "not decided: player." + std::string(key) + " names code without source";
                return out;
            }
        }
    }
    if (!extra_modules.empty()) {
        out.decided = false;
        out.finding = "not decided: native module " + std::string(platform::file_name(extra_modules.front())) + " has no source here";
        return out;
    }
    const std::string own_code = platform::normalize(platform::join(platform::absolute_path(root), "cache/code")) + "/";
    for (const std::string& code : extra_assemblies) {
        if (!platform::normalize(platform::absolute_path(code)).starts_with(own_code)) {
            out.decided = false;
            out.finding = "not decided: assembly " + std::string(platform::file_name(code)) + " has no source in the project";
            return out;
        }
    }

    std::vector<assets::GamePackage> packages;
    std::string pkg_err;
    if (!assets::read_packages(root, packages, pkg_err)) {
        out.decided = false;
        out.finding = "not decided: packages did not read: " + pkg_err;
        return out;
    }
    const std::string root_canon = canonical_or_resolved(root);
    std::vector<std::string> scanned_roots{root_canon};
    for (const assets::GamePackage& pkg : packages) {
        if (!pkg.modules.empty()) {
            out.decided = false;
            out.finding = "not decided: package " + pkg.name + " has native modules";
            return out;
        }
        if (!pkg.assemblies.empty() && pkg.project_file.empty()) {
            out.decided = false;
            out.finding = "not decided: package " + pkg.name + " ships prebuilt assemblies without source";
            return out;
        }
        const std::string pdir = pkg.linked.empty() ? pkg.folder : pkg.linked;
        scanned_roots.push_back(canonical_or_resolved(pdir));
    }

    std::set<std::string, std::less<>> seen_files;
    std::set<std::string, std::less<>> seen_msbuild;
    std::vector<ScannedFile> files;
    collect_sources(root, root, left_out, root_canon, scanned_roots, seen_files, seen_msbuild, files, out, true, 0);
    if (out.decided) scan_msbuild_above(root, root_canon, scanned_roots, seen_msbuild, out);
    const std::string src_dir = platform::join(root, "source");
    if (out.decided && platform::is_directory(src_dir)) scan_msbuild_above(src_dir, root_canon, scanned_roots, seen_msbuild, out);
    for (const assets::GamePackage& pkg : packages) {
        if (!out.decided) return out;
        const std::string pdir = pkg.linked.empty() ? pkg.folder : pkg.linked;
        collect_sources(pdir, pdir, left_out, root_canon, scanned_roots, seen_files, seen_msbuild, files, out, true, 0);
        if (out.decided) scan_msbuild_above(pdir, root_canon, scanned_roots, seen_msbuild, out);
    }
    if (!out.decided) return out;

    const std::unordered_map<std::string, UniqueConst> unique_consts = collect_unique_const_strings(files);
    for (const ScannedFile& f : files) {
        if (!out.decided) return out;
        scan_source_file(f, unique_consts, db, out);
    }

    if (out.decided) {
        if (out.literal_textures.empty()) {
            out.finding = "no by-path texture loads found";
        } else {
            out.finding = std::to_string(out.literal_textures.size()) + " literal by-path texture" +
                          (out.literal_textures.size() == 1 ? "" : "s") + " found";
        }
    }
    return out;
}

std::string describe_texture_plan_form(const renderer::DerivedTexturePlan& plan) {
    std::string out = std::string(assets::role_name(plan.role));
    out += plan.srgb ? ", sRGB" : ", linear";
    if (plan.role == assets::TextureRole::Normal) out += plan.rgb_normal ? ", 3ch" : ", 2ch";
    out += " (";
    out += rhi::format_name(plan.target.format);
    out += ")";
    return out;
}


bool read_textures_by_path_json(const scene::Project& project, std::string_view profile_name, Value& out, std::string& error) {
    TexturesByPathPolicy effective;
    std::string source;
    if (!resolve_textures_by_path_policy(project, profile_name.empty() ? std::string_view("desktop") : profile_name, std::nullopt, effective, source, error)) return false;
    bool own_present = false;
    TexturesByPathPolicy own;
    if (profile_name.empty()) {
        if (!parse_textures_by_path_setting(project.settings(), own_present, own, error)) return false;
    } else {
        for (const scene::Profile& pr : project.profiles()) {
            if (pr.name == profile_name) {
                if (!parse_textures_by_path_setting(pr.settings, own_present, own, error)) return false;
                break;
            }
        }
    }
    Array folders;
    for (const std::string& f : effective.folders) folders.emplace_back(f);
    Object obj;
    obj.emplace_back("profile", Value(std::string(profile_name)));
    obj.emplace_back("mode", Value(std::string(textures_by_path_mode_name(effective.mode))));
    obj.emplace_back("folders", Value(std::move(folders)));
    obj.emplace_back("effective", textures_by_path_json_value(effective));
    obj.emplace_back("source", Value(source));
    obj.emplace_back("value", own_present ? textures_by_path_json_value(own) : Value());
    out = Value(std::move(obj));
    return true;
}

}  // namespace jage::build
