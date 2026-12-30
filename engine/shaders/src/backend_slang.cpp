// The Slang backend of a cache miss: the compile, the engine's buffer limits, the uniformity pass and the SPIRV-Cross paths (manual 07).
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <slang-tag-version.h>

#include "backend.hpp"
#include "slang_compile.hpp"
#include "spirv_vulkan.hpp"
#include "jage/platform/file.hpp"

namespace jage::shaders::backend {
namespace {

static_assert(std::string_view(SLANG_TAG_VERSION) == std::string_view(JAGE_SLANG_VERSION_TEXT), "the linked Slang is the pinned release the derivation keys name");

// A WGSL slot unit of its own: one of the slot arrays' names, its unit number and, for its sampler, an S.
bool separate_slot_unit(std::string_view name) {
    for (const std::string_view array : {std::string_view("gSlots2D"), std::string_view("gSlotsCube"), std::string_view("gSlotsArray"), std::string_view("gSlots3D")}) {
        if (!name.starts_with(array) || name.size() == array.size()) continue;
        std::string_view digits = name.substr(array.size());
        if (digits.ends_with('S')) digits.remove_suffix(1);  // the unit's sampler
        if (!digits.empty() && digits.size() <= 2 && std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) return true;
    }
    return false;
}

// Slang 2026.19's stray IO attributes, which WGSL refuses (manual 07, "Texture slots"): repeated @location in a copied struct,
// @interpolate without @location.
void strip_attribute(std::string& line, std::string_view attribute) {
    const std::size_t at = line.find(attribute);
    if (at == std::string::npos) return;
    const std::size_t close = line.find(')', at);
    if (close != std::string::npos) line.erase(at, close + 1 - at);
}
void repair_wgsl_io(std::string& text) {
    std::vector<std::string> lines;
    for (std::size_t at = 0; at <= text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        lines.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].starts_with("struct ") || i + 1 >= lines.size() || lines[i + 1] != "{") continue;
        std::size_t close = i + 2;
        while (close < lines.size() && lines[close] != "};") ++close;
        std::vector<std::string> seen;
        bool repeated = false;
        for (std::size_t k = i + 2; k < close; ++k) {
            const std::size_t at = lines[k].find("@location(");
            if (at == std::string::npos) continue;
            const std::string loc = lines[k].substr(at, lines[k].find(')', at) - at);
            repeated = repeated || std::find(seen.begin(), seen.end(), loc) != seen.end();
            seen.push_back(loc);
        }
        if (repeated) for (std::size_t k = i + 2; k < close; ++k) strip_attribute(lines[k], "@location(");
        i = close;
    }
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("@location(") == std::string::npos) strip_attribute(lines[i], "@interpolate(");
        out += lines[i];
        if (i + 1 < lines.size()) out += '\n';
    }
    text.swap(out);
}

bool wgsl_name_char(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

// An expression that may run unconditionally: no call to a function of the text, no texture read, atomic or barrier.
bool wgsl_pure(std::string_view e, const std::vector<std::string>& functions) {
    for (std::size_t at = 0; at < e.size(); ++at) {
        if (e[at] != '(' || at == 0 || !wgsl_name_char(e[at - 1])) continue;
        std::size_t begin = at;
        while (begin > 0 && wgsl_name_char(e[begin - 1])) --begin;
        const std::string_view name = e.substr(begin, at - begin);
        if (name.starts_with("texture") || name.starts_with("atomic") || name.ends_with("Barrier")) return false;
        if (std::find(functions.begin(), functions.end(), name) != functions.end()) return false;
    }
    return true;
}

// "<indent><target> = <value>;": the target and the value, or false.
bool wgsl_assignment(std::string_view line, std::string_view indent, std::string_view& target, std::string_view& value) {
    if (!line.starts_with(indent) || !line.ends_with(';')) return false;
    const std::string_view s = line.substr(indent.size(), line.size() - indent.size() - 1);
    const std::size_t eq = s.find(" = ");
    if (eq == std::string_view::npos || eq == 0) return false;
    target = s.substr(0, eq);
    value = s.substr(eq + 3);
    for (const char c : target)
        if (!wgsl_name_char(c) && c != '.' && c != '[' && c != ']') return false;
    return !value.empty();
}

// A target WGSL's select takes: a variable of scalar or vector type, or a swizzle of a vector, by its declaration above line `at`.
bool wgsl_select_target(const std::vector<std::string>& lines, std::size_t at, std::string_view target) {
    const std::size_t dot = target.find('.');
    const std::string_view root = target.substr(0, dot);
    if (root.find('[') != std::string_view::npos) return false;
    if (dot != std::string_view::npos) {
        const std::string_view swizzle = target.substr(dot + 1);
        if (swizzle.empty() || swizzle.size() > 4 || swizzle.find_first_not_of("xyzwrgba") != std::string_view::npos) return false;
    }
    const std::string decl = "var " + std::string(root) + " : ";
    for (std::size_t k = at; k-- > 0;) {
        const std::size_t p = lines[k].find(decl);
        if (p == std::string::npos) {
            if (lines[k].starts_with("fn ")) return false;
            continue;
        }
        const std::string_view type = std::string_view(lines[k]).substr(p + decl.size());
        const bool vector = type.starts_with("vec");
        const bool scalar = type.starts_with("f32") || type.starts_with("i32") || type.starts_with("u32") || type.starts_with("bool") || type.starts_with("f16");
        return dot == std::string_view::npos ? vector || scalar : vector;
    }
    return false;
}

// WebGPU's guaranteed sampled textures and samplers a stage: what a WGSL text binds, units and pass textures together (manual 07, "Pass textures").
std::string wgsl_binding_excess(std::string_view text) {
    std::uint32_t textures = 0, samplers = 0;
    for (std::size_t at = text.find("@binding("); at != std::string_view::npos; at = text.find("@binding(", at + 1)) {
        const std::size_t end = text.find(';', at);
        const std::string_view decl = text.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at);
        const std::size_t colon = decl.rfind(':');
        if (colon == std::string_view::npos) continue;
        std::string_view type = decl.substr(colon + 1);
        while (!type.empty() && type.front() == ' ') type.remove_prefix(1);
        if (type.starts_with("texture_") && !type.starts_with("texture_storage")) ++textures;
        else if (type.starts_with("sampler")) ++samplers;
    }
    if (textures <= kWgslStageTextures && samplers <= kWgslStageTextures) return {};
    return "binds " + std::to_string(textures) + " sampled textures and " + std::to_string(samplers) + " samplers, WebGPU guarantees " + std::to_string(kWgslStageTextures) +
           " of each a stage; lower the family's JAGE_SLOTS_<type>_WGSL (manual 07, \"Pass textures\")";
}

// Slang writes each ?: of WGSL as an if/else assigning one variable; a software adapter's loop analysis doubles its walk at every such
// merge (manual 07, "Texture slots"), so a pair of pure arms becomes one select, innermost first, until none is left.
void fold_wgsl_selects(std::string& text) {
    std::vector<std::string> lines;
    for (std::size_t at = 0; at <= text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        lines.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    std::vector<std::string> functions;
    for (const std::string& l : lines) {
        if (!l.starts_with("fn ")) continue;
        const std::size_t open = l.find('(');
        if (open != std::string::npos) functions.push_back(l.substr(3, open - 3));
    }
    for (bool changed = true; changed;) {
        changed = false;
        std::vector<std::string> out;
        out.reserve(lines.size());
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const std::string& l = lines[i];
            const std::size_t first = l.find_first_not_of(' ');
            if (first != std::string::npos && i + 7 < lines.size() && l.compare(first, 3, "if(") == 0 && l.ends_with(')')) {
                const std::string indent = l.substr(0, first);
                const std::string_view cond = std::string_view(l).substr(first + 3, l.size() - first - 4);
                std::string_view ta, va, tb, vb;
                if (lines[i + 1] == indent + "{" && lines[i + 3] == indent + "}" && lines[i + 4] == indent + "else" && lines[i + 5] == indent + "{" && lines[i + 7] == indent + "}" &&
                    wgsl_assignment(lines[i + 2], indent + "    ", ta, va) && wgsl_assignment(lines[i + 6], indent + "    ", tb, vb) && ta == tb && wgsl_pure(cond, functions) &&
                    wgsl_pure(va, functions) && wgsl_pure(vb, functions) && wgsl_select_target(out, out.size(), ta)) {
                    // each argument in parentheses: WGSL reads "a < b, c > d" as a template list
                    out.push_back(indent + std::string(ta) + " = select((" + std::string(vb) + "), (" + std::string(va) + "), (" + std::string(cond) + "));");
                    i += 7;
                    changed = true;
                    continue;
                }
            }
            out.push_back(l);
        }
        lines.swap(out);
    }
    std::string joined;
    joined.reserve(text.size());
    for (std::size_t i = 0; i < lines.size(); ++i) {
        joined += lines[i];
        if (i + 1 < lines.size()) joined += '\n';
    }
    text.swap(joined);
}

// Slang 2026.19 numbers a WGSL vertex entry's inputs apart from its reflection (TEXCOORD1 takes location 1): each input gets its reflected location.
bool number_wgsl_vertex_inputs(std::string& text, const std::vector<VertexInput>& inputs, std::string& why) {
    std::vector<std::uint32_t> locations;
    for (const VertexInput& in : inputs) {
        const bool system = in.semantic.size() >= 3 && (in.semantic[0] == 'S' || in.semantic[0] == 's') && (in.semantic[1] == 'V' || in.semantic[1] == 'v') && in.semantic[2] == '_';
        if (!system) locations.push_back(in.location);
    }
    const std::size_t entry = text.find("@vertex");
    const std::size_t open = entry == std::string::npos ? std::string::npos : text.find('(', text.find("fn ", entry));
    if (open == std::string::npos) return locations.empty();
    std::vector<std::size_t> marks;  // the offsets of the inputs' "@location(", in parameter order
    std::size_t close = open + 1;
    for (int depth = 1; close < text.size() && depth > 0; ++close) depth += text[close] == '(' ? 1 : text[close] == ')' ? -1 : 0;
    std::size_t begin = open + 1;
    for (std::size_t i = begin, depth = 0; i < close; ++i) {
        if (text[i] == '(' || text[i] == '<') ++depth;
        else if ((text[i] == ')' || text[i] == '>') && depth > 0) --depth;
        if ((text[i] != ',' || depth != 0) && i + 1 != close) continue;
        const std::string_view param(text.data() + begin, i - begin);
        if (const std::size_t at = param.find("@location("); at != std::string_view::npos) {
            marks.push_back(begin + at);
        } else if (param.find("@builtin(") == std::string_view::npos) {
            std::string_view type = param.substr(param.find(':') == std::string_view::npos ? param.size() : param.find(':') + 1);
            while (!type.empty() && type.front() == ' ') type.remove_prefix(1);
            while (!type.empty() && (type.back() == ' ' || type.back() == ')')) type.remove_suffix(1);
            const std::size_t head = type.empty() ? std::string::npos : text.find("struct " + std::string(type) + "\n{");
            const std::size_t tail = head == std::string::npos ? std::string::npos : text.find("\n};", head);
            for (std::size_t field = head == std::string::npos ? std::string::npos : text.find("@location(", head); field != std::string::npos && field < tail; field = text.find("@location(", field + 1)) marks.push_back(field);
        }
        begin = i + 1;
    }
    if (marks.size() != locations.size()) {
        why = "the WGSL vertex entry declares " + std::to_string(marks.size()) + " located inputs, its reflection " + std::to_string(locations.size());
        return false;
    }
    std::vector<std::pair<std::size_t, std::uint32_t>> edits;
    for (std::size_t k = 0; k < marks.size(); ++k) edits.emplace_back(marks[k], locations[k]);
    std::sort(edits.begin(), edits.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [mark, location] : edits) {
        const std::size_t digits = mark + 10, end = text.find(')', digits);
        text.replace(digits, end - digits, std::to_string(location));
    }
    return true;
}

// The engine's own globals: the push block and the bindless tables of rhi/bindless.slang.
bool engine_binding(std::string_view name) {
    if (separate_slot_unit(name)) return true;
    return name == "gPush" || name == "JageSlotMap" || name == "JageRecordMap" || name == "gSlots2D" || name == "gSlotsCube" || name == "gSlotsArray" || name == "gSlots3D" || name == "gRecords" || name == "gTextures" || name == "gTexturesCube" || name == "gTexturesArray" || name == "gTextures3D" || name == "gTexturesMS" || name == "gSamplers" || name == "gBuffers";
}

// The result of a compile that read files the key did not hash: nothing of it may reach the cache, under any key.
CompileResult unhashed_failure(const CompileRequest& req, std::uint64_t key, const std::vector<std::string>& unhashed) {
    std::string files;
    for (const std::string& f : unhashed) files += (files.empty() ? "" : ", ") + f;
    CompileResult r;
    r.key = key;
    r.diagnostics = "error: Slang read " + files + " for " + std::string(platform::file_name(req.source_path)) + " " + req.entry + ", which the derivation key did not hash. The key follows an import or include written as plain text: a macro in the name, a line continued with a backslash or a bare carriage return as a line end hides the file from it, and so does a file that appeared after the key was computed\n";
    return r;
}

bool ident_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

bool skip_trivia(std::string_view s, std::size_t& p) noexcept {
    if (p + 1 < s.size() && s[p] == '/' && s[p + 1] == '/') {
        const std::size_t nl = s.find('\n', p + 2);
        p = nl == std::string_view::npos ? s.size() : nl;
        return true;
    }
    if (p + 1 < s.size() && s[p] == '/' && s[p + 1] == '*') {
        const std::size_t end = s.find("*/", p + 2);
        p = end == std::string_view::npos ? s.size() : end + 2;
        return true;
    }
    if (s[p] == '"' || s[p] == '\'') {
        const char q = s[p++];
        while (p < s.size() && s[p] != q) { if (s[p] == '\\' && p + 1 < s.size()) ++p; ++p; }
        if (p < s.size()) ++p;
        return true;
    }
    return false;
}

bool has_token(std::string_view s, std::string_view tok) noexcept {
    if (tok.empty()) return false;
    const bool lead_id = ident_char(tok.front()), tail_id = ident_char(tok.back());
    for (std::size_t p = 0; p + tok.size() <= s.size();) {
        if (skip_trivia(s, p)) continue;
        if (s.compare(p, tok.size(), tok) == 0 &&
            (!lead_id || p == 0 || !ident_char(s[p - 1])) &&
            (!tail_id || p + tok.size() == s.size() || !ident_char(s[p + tok.size()]))) {
            return true;
        }
        ++p;
    }
    return false;
}

bool uses_implicit_sample(std::string_view msl) noexcept {
    for (const std::string_view token : {".sample(", ".sample_compare("}) {
        for (std::size_t p = 0; p + token.size() <= msl.size();) {
            if (skip_trivia(msl, p)) continue;
            if (msl.compare(p, token.size(), token) != 0) { ++p; continue; }
            const std::size_t open = p + token.size() - 1;
            std::size_t i = open + 1;
            int depth = 1;
            while (i < msl.size() && depth > 0) {
                if (skip_trivia(msl, i)) continue;
                if (msl[i] == '(') ++depth;
                else if (msl[i] == ')') --depth;
                ++i;
            }
            const std::size_t len = i > open + 1 ? i - open - (depth == 0 ? 2 : 1) : 0;
            const std::string_view args = msl.substr(open + 1, len);
            if (!has_token(args, "level(") && !has_token(args, "gradient2d(") &&
                !has_token(args, "gradient3d(") && !has_token(args, "gradientcube(")) {
                return true;
            }
            p = open + 1;
        }
    }
    return false;
}

bool uses_quad_derivatives(std::string_view msl) noexcept {
    return has_token(msl, "dfdx(") || has_token(msl, "dfdy(") || has_token(msl, "fwidth(") ||
           has_token(msl, ".calculate_clamped_lod(") || has_token(msl, ".calculate_unclamped_lod(") ||
           uses_implicit_sample(msl);
}

// A live [[barycentric_coord]] read forces per-triangle 2x2 quads on Apple GPUs without discard_fragment, keeping TBDR HSR.
bool per_triangle_quads(std::string& msl, std::string& reason) {
    if (has_token(msl, "[[barycentric_coord]]") || has_token(msl, "discard_fragment") || !uses_quad_derivatives(msl)) return true;

    const auto skip_ws = [&](std::size_t& p) {
        while (p < msl.size()) {
            if (msl[p] == ' ' || msl[p] == '\t' || msl[p] == '\n' || msl[p] == '\r') { ++p; continue; }
            if (skip_trivia(msl, p)) continue;
            break;
        }
    };
    const auto skip_attrs = [&](std::size_t& p) {
        while (p + 1 < msl.size() && msl[p] == '[' && msl[p + 1] == '[') {
            p += 2;
            int depth = 2;
            while (p < msl.size() && depth > 0) {
                if (skip_trivia(msl, p)) continue;
                if (msl[p] == '[') ++depth;
                else if (msl[p] == ']') --depth;
                ++p;
            }
            skip_ws(p);
        }
    };

    std::size_t params_open = std::string::npos, params_close = std::string::npos;
    std::size_t body_open = std::string::npos;
    std::string ret_type;
    bool found_void = false;

    for (const std::string_view marker : {"[[fragment]]", "fragment"}) {
        const bool is_word = marker == "fragment";
        for (std::size_t at = 0; at + marker.size() <= msl.size() && body_open == std::string::npos;) {
            if (skip_trivia(msl, at)) continue;
            if (msl.compare(at, marker.size(), marker) != 0) { ++at; continue; }
            const std::size_t after = at + marker.size();
            if (is_word && ((at > 0 && ident_char(msl[at - 1])) || (after < msl.size() && ident_char(msl[after])))) { at = after; continue; }
            std::size_t p = after;
            skip_ws(p);
            skip_attrs(p);
            if (p + 6 < msl.size() && msl.compare(p, 6, "struct") == 0 && !ident_char(msl[p + 6])) { p += 6; skip_ws(p); }
            const std::size_t rt_start = p;
            int angle = 0;
            while (p < msl.size() && (angle > 0 || (msl[p] != ' ' && msl[p] != '\t' && msl[p] != '\n' && msl[p] != '\r' && msl[p] != '('))) {
                if (msl[p] == '<') ++angle;
                else if (msl[p] == '>' && angle > 0) --angle;
                ++p;
            }
            std::string rt = msl.substr(rt_start, p - rt_start);
            if (rt.empty()) { at = after; continue; }
            skip_ws(p);
            skip_attrs(p);
            const std::size_t name_start = p;
            while (p < msl.size() && ident_char(msl[p])) ++p;
            if (p == name_start) { at = after; continue; }
            skip_ws(p);
            if (p >= msl.size() || msl[p] != '(') { at = after; continue; }
            const std::size_t po = p++;
            int depth = 1;
            while (p < msl.size() && depth > 0) {
                if (skip_trivia(msl, p)) continue;
                if (msl[p] == '(') ++depth;
                else if (msl[p] == ')') --depth;
                ++p;
            }
            if (depth != 0) { at = after; continue; }
            const std::size_t pc = p - 1;
            skip_ws(p);
            if (p >= msl.size() || msl[p] != '{') { at = after; continue; }
            const std::size_t bo = p++;
            int bdepth = 1;
            while (p < msl.size() && bdepth > 0) {
                if (skip_trivia(msl, p)) continue;
                if (msl[p] == '{') ++bdepth;
                else if (msl[p] == '}') --bdepth;
                ++p;
            }
            if (bdepth != 0) { at = after; continue; }
            if (rt == "void") { found_void = true; at = after; continue; }
            ret_type = std::move(rt);
            params_open = po;
            params_close = pc;
            body_open = bo;
        }
        if (body_open != std::string::npos) break;
    }
    if (body_open == std::string::npos) {
        reason = found_void ? "the Metal quad guard cannot rewrite a void fragment stage"
                            : "the Metal quad guard found no fragment entry to rewrite";
        return false;
    }

    // the guard is the stage's first statement: around its return value it kills Apple's compiler at more than one sample under shader validation
    msl.insert(body_open + 1, "\n    if (as_type<uint>(_jage_bary.x) == 0x7F800001u) return " + ret_type + "{};");
    bool empty_params = true;
    for (std::size_t p = params_open + 1; p < params_close; ++p) {
        if (msl[p] != ' ' && msl[p] != '\t' && msl[p] != '\n' && msl[p] != '\r') { empty_params = false; break; }
    }
    msl.insert(params_close, empty_params ? "float3 _jage_bary [[barycentric_coord]]" : ", float3 _jage_bary [[barycentric_coord]]");
    return true;
}

// A vertex stage's Metal position output is invariant, which MTLCompileOptions.preserveInvariance and -fpreserve-invariance honour
void invariant_msl_position(std::string& msl) {
    static constexpr std::string_view kPlain = "[[position]]", kInvariant = "[[position, invariant]]";
    for (std::size_t at = msl.find(kPlain); at != std::string::npos; at = msl.find(kPlain, at + kInvariant.size())) msl.replace(at, kPlain.size(), kInvariant);
}

// Slang writes a centroid input as [[center_perspective]] in Metal, and no other modifier as that
void centroid_msl_inputs(std::string& msl) {
    static constexpr std::string_view kSlang = "[[center_perspective]]", kCentroid = "[[centroid_perspective]]";
    for (std::size_t at = msl.find(kSlang); at != std::string::npos; at = msl.find(kSlang, at + 1)) {
        const std::string_view member = std::string_view(msl).substr(at, msl.find(';', at) - at);
        if (member.find("[[user(") != std::string_view::npos) msl.replace(at, kSlang.size(), kCentroid);
    }
}

// Runs the uniformity pass on the SPIR-V form of the entry; a finding recompiles with debug lines for its location.
bool check_uniformity(const Miss& m, const std::vector<std::string>& spirv_defines, const std::vector<std::uint8_t>* spirv, CompileResult& r) {
    const CompileRequest& req = *m.request;
    std::vector<std::uint8_t> code;
    std::string diag;
    std::vector<std::string> unhashed;
    if (spirv == nullptr) {
        if (!slang_boundary::compile_entry(req, *m.source, *m.hashed, Target::Spirv, true, false, spirv_defines, *m.search, *m.roots, code, diag, nullptr, &unhashed, m.sessions, slang_boundary::Keep::Check)) {
            r.diagnostics += "the uniformity rule needs the SPIR-V form of " + req.entry + ", which failed: " + diag;
            return false;
        }
        if (!unhashed.empty()) { r = unhashed_failure(req, r.key, unhashed); return false; }
        spirv = &code;
    }
    auto scan = [&](const std::vector<std::uint8_t>& bytes, bool& ok, bool measure_compute) {
        std::vector<std::uint32_t> words(bytes.size() / 4);
        std::memcpy(words.data(), bytes.data(), words.size() * 4);
        if (measure_compute && req.stage == Stage::Compute) {
            const SpirvComputeStats stats = spirv_compute_stats(words);
            r.shared_memory_bytes = stats.shared_bytes;
            r.compute_storage_buffers = stats.storage_buffers;
            r.compute_storage_images = stats.storage_images;
        }
        return find_non_uniform_resource_indexing(words, ok);
    };
    bool ok = false;
    r.non_uniform = scan(*spirv, ok, true);
    if (!ok) { r.diagnostics += "the uniformity pass cannot read the SPIR-V of " + req.entry; return false; }
    if (!r.non_uniform.empty()) {
        std::vector<std::uint8_t> lines;
        if (slang_boundary::compile_entry(req, *m.source, *m.hashed, Target::Spirv, true, true, spirv_defines, *m.search, *m.roots, lines, diag, nullptr, &unhashed, m.sessions)) {
            if (!unhashed.empty()) { r = unhashed_failure(req, r.key, unhashed); return false; }
            bool ok2 = false;
            std::vector<NonUniformAccess> located = scan(lines, ok2, false);
            if (ok2 && !located.empty()) r.non_uniform = std::move(located);
        }
    }
    return true;
}

std::atomic<bool> g_withheld{false};
}  // namespace

bool present() noexcept { return !g_withheld.load(std::memory_order_relaxed); }

void withhold(bool withheld) noexcept { g_withheld.store(withheld, std::memory_order_relaxed); }

void release() noexcept { slang_boundary::release(); }

void enter_batch() noexcept { slang_boundary::enter_batch(); }

void leave_batch() noexcept { slang_boundary::leave_batch(); }
void release_thread() noexcept { slang_boundary::release_thread(); }
std::shared_ptr<slang_boundary::Sessions> open_sessions() { return slang_boundary::open_sessions(); }

bool check(const Miss& m, CompileResult& r) { return r.ok = check_uniformity(m, *m.spirv_defines, nullptr, r); }

void compile(const Miss& m, CompileResult& r) {
    const CompileRequest& req = *m.request;
    // every Slang call of the compile, reflection included, runs behind the exception boundary (slang_compile.cpp)
    std::vector<std::string> unhashed;
    if (!slang_boundary::compile_entry(req, *m.source, *m.hashed, req.target, req.optimize, req.debug_info, *m.defines, *m.search, *m.roots, r.code, r.diagnostics, &r, &unhashed, m.sessions, slang_boundary::Keep::Code)) return;
    if (!unhashed.empty()) { r = unhashed_failure(req, r.key, unhashed); return; }
    if (r.threadgroup.empty()) r.threadgroup = {0, 0, 0};
    // the parameter-block cap: 12 constant and storage buffers besides the engine's own on every platform
    std::uint32_t parameter_buffers = 0;
    std::string names;
    for (const Binding& b : r.bindings) {
        if (engine_binding(b.name) || (b.kind != BindingKind::ConstantBuffer && b.kind != BindingKind::StorageBuffer)) continue;
        ++parameter_buffers;
        names += (names.empty() ? "" : ", ") + b.name;
    }
    if (parameter_buffers > kMaxParameterBuffers) {
        r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " declares " + std::to_string(parameter_buffers) + " parameter-block buffers (" + names + "), the engine allows " + std::to_string(kMaxParameterBuffers) + " on every platform; merge buffers or read data through the bindless buffer table\n";
        return;
    }
    // parameter textures: 8 a shader, 4 of them storage textures, and only where the profile has them
    std::uint32_t parameter_textures = 0, storage_textures = 0;
    std::string texture_names;
    for (const Binding& b : r.bindings) {
        if (engine_binding(b.name) || (b.kind != BindingKind::Texture && b.kind != BindingKind::StorageTexture)) continue;
        ++parameter_textures;
        texture_names += (texture_names.empty() ? "" : ", ") + b.name;
        if (b.kind == BindingKind::StorageTexture) ++storage_textures;
    }
    if (parameter_textures > kMaxParameterTextures || storage_textures > kMaxStorageTextures) {
        r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " declares " + std::to_string(parameter_textures) + " parameter textures (" + texture_names + "), " + std::to_string(storage_textures) + " of them storage textures; the engine allows " + std::to_string(kMaxParameterTextures) + " and " + std::to_string(kMaxStorageTextures) + " on every platform (manual 08, \"Storage textures\"); read the others through the bindless table\n";
        return;
    }
    // D3D12's root signature budget on every platform: push DWORDs, two per parameter buffer and per table view, one per parameter texture
    {
        std::uint32_t push_dwords = 0, views = 0;
        for (const Binding& b : r.bindings) {
            if (b.name == "gPush" || b.kind == BindingKind::PushConstant) push_dwords = std::max<std::uint32_t>(push_dwords, (std::min<std::uint32_t>(b.size, 128u) + 3u) / 4u);
            else if (engine_binding(b.name) && !separate_slot_unit(b.name)) ++views;  // a WGSL unit is no table D3D12 would bind
        }
        const std::uint32_t dwords = push_dwords + 2u * (parameter_buffers + views) + parameter_textures;
        if (dwords > kRootSignatureDwords) {
            r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " needs " + std::to_string(dwords) + " root signature DWORDs (push block " + std::to_string(push_dwords) + ", " + std::to_string(parameter_buffers) + " parameter buffers and " + std::to_string(views) + " handle-table views at two each, " + std::to_string(parameter_textures) + " parameter textures at one each), the engine allows " + std::to_string(kRootSignatureDwords) + "; drop a parameter buffer or shrink the push block\n";
            return;
        }
    }
    if (const std::string excess = constant_buffer_excess(r.bindings, m.rules.max_constant_buffers); !excess.empty()) {
        r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " " + excess + "\n";
        return;
    }
    if (const std::string excess = constant_buffer_bytes_excess(r.bindings, m.rules.max_constant_buffer_bytes); !excess.empty()) {
        r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " " + excess + "\n";
        return;
    }
    const bool glsl_es_compute = target_info(req.target).spirv_to_glsl_es && req.stage == Stage::Compute;
    std::vector<std::string> glsl_es_spirv_defs;
    if (glsl_es_compute) {
        glsl_es_spirv_defs = *m.spirv_defines;
        std::replace(glsl_es_spirv_defs.begin(), glsl_es_spirv_defs.end(), std::string("JAGE_GLSL_ES_COMPUTE=0"), std::string("JAGE_GLSL_ES_COMPUTE=1"));
    }
    if (!m.check_later && !check_uniformity(m, glsl_es_compute ? glsl_es_spirv_defs : *m.spirv_defines, target_info(req.target).vulkan_layout && req.optimize && !req.debug_info ? &r.code : nullptr, r)) return;
    // Slang spells no invariant position (manual 07, "Invariant positions")
    if (req.stage == Stage::Vertex && target_info(req.target).slang_target == "SLANG_SPIRV") invariant_position(r.code);
    if (target_info(req.target).vulkan_layout) {
        const bool platform_fetch = std::find(m.defines->begin(), m.defines->end(), "JAGE_BINDLESS_PLATFORM_FETCH=1") != m.defines->end();
        std::string d2;
        if (!vulkan_layout(r.code, r.bindings, platform_fetch, d2)) { r.diagnostics += d2; return; }
        if (!validate_spirv(r.code, d2)) { r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + ": " + d2 + "\n"; return; }
    }
    if (target_info(req.target).spirv_to_metal) {
        std::string msl, d2;
        if (!spirv_to_metal(r.code, msl, d2)) { r.diagnostics += d2; return; }
        r.code.assign(msl.begin(), msl.end());
    }
    if (req.target == Target::Wgsl) {
        std::string text(r.code.begin(), r.code.end());
        repair_wgsl_io(text);
        fold_wgsl_selects(text);
        if (std::string why; req.stage == Stage::Vertex && !number_wgsl_vertex_inputs(text, r.inputs, why)) {
            r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + ": " + why + "\n";
            return;
        }
        // derivatives in non-uniform control flow, as the other targets take them: WGSL's own switch for it
        if (req.stage == Stage::Fragment) text.insert(0, "diagnostic(off, derivative_uniformity);\n");
        r.code.assign(text.begin(), text.end());
        if (const std::string excess = wgsl_binding_excess(text); !excess.empty()) {
            r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + " " + excess + "\n";
            return;
        }
    }
    if (target_info(req.target).spirv_to_glsl_es) {
        std::string text, d2;
        if (!spirv_to_glsl_es(r.code, req.stage, req.stage == Stage::Compute ? 310u : 300u, target_info(req.target).indexed_slots, text, r.bindings, r.outputs, d2)) {
            r.diagnostics += (d2.starts_with("error: ") ? "" : "error: ") + std::string(platform::file_name(req.source_path)) + " " + req.entry + ": " + (d2.starts_with("error: ") ? d2.substr(7) : d2 + "\n");
            return;
        }
        r.code.assign(text.begin(), text.end());
    }
    if (req.stage == Stage::Vertex && target_info(req.target).code == core::ShaderCode::Metal) {
        std::string msl(r.code.begin(), r.code.end());
        invariant_msl_position(msl);
        r.code.assign(msl.begin(), msl.end());
    }
    if (req.stage == Stage::Fragment && target_info(req.target).slang_target == "SLANG_METAL") {
        std::string msl(r.code.begin(), r.code.end());
        centroid_msl_inputs(msl);
        r.code.assign(msl.begin(), msl.end());
    }
    if (req.stage == Stage::Fragment && target_info(req.target).code == core::ShaderCode::Metal && m.metal_quad_guard) {
        std::string msl(r.code.begin(), r.code.end());
        std::string reason;
        if (!per_triangle_quads(msl, reason)) {
            r.diagnostics += "error: " + std::string(platform::file_name(req.source_path)) + " " + req.entry + ": " + reason + "\n";
            return;
        }
        r.code.assign(msl.begin(), msl.end());
    }
    // a source that declares JAGE_PRECISE_FLOAT keeps IEEE products and sums in Metal, whose runtime compile takes fast math otherwise
    if (target_info(req.target).code == core::ShaderCode::Metal && precise_float(*m.source)) {
        static constexpr std::string_view kPrecise = "#pragma METAL fp math_mode(safe)\n#pragma METAL fp contract(off)\n";
        r.code.insert(r.code.begin(), kPrecise.begin(), kPrecise.end());
    }
    r.ok = true;
}

}  // namespace jage::shaders::backend
