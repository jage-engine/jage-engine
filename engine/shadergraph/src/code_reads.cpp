// What the code of a Custom Function reads beside its arguments (manual 21, "Shadows that rest").
// source: own, manual 21 "Generated code"
#include <algorithm>
#include <array>
#include <cctype>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/library.hpp"

namespace jage::shadergraph {
namespace {

// Names a call may use without reading the frame: the shading language's own functions.
constexpr std::string_view kIntrinsics[] = {
    "abs", "acos", "acosh", "all", "and", "any", "asfloat", "asin", "asinh", "asint", "asuint", "atan", "atan2", "atanh", "ceil", "clamp", "clip", "cos", "cosh", "countbits", "cross",
    "ddx", "ddx_coarse", "ddx_fine", "ddy", "ddy_coarse", "ddy_fine", "degrees", "determinant", "distance", "dot", "exp", "exp2", "f16tof32", "f32tof16", "faceforward", "firstbithigh",
    "firstbitlow", "floor", "fma", "fmod", "frac", "frexp", "fwidth", "isfinite", "isinf", "isnan", "ldexp", "length", "lerp", "log", "log10", "log2", "mad", "max", "min", "modf", "mul",
    "normalize", "or", "pow", "radians", "rcp", "reflect", "refract", "reversebits", "round", "rsqrt", "saturate", "select", "sign", "sin", "sincos", "sinh", "smoothstep", "sqrt", "step",
    "tan", "tanh", "transpose", "trunc"};
constexpr std::string_view kKeywords[] = {"break", "case", "const", "continue", "default", "discard", "do", "else", "false", "for", "if", "in", "inline", "inout", "out", "precise",
                                          "public", "return", "static", "struct", "switch", "this", "true", "typedef", "void", "while"};
constexpr std::string_view kObjects[] = {"SGGradient", "SGSamplerState", "SGTexture2D", "SGTexture2DArray", "SGTexture3D", "SGTextureCube"};
// The runtime's functions of their arguments, of a texture they are given and of the object's matrix.
constexpr std::string_view kStill[] = {
    "sg_decode_hdr", "sg_fresnel_dielectric", "sg_fresnel_transmission_schlick", "sg_hash_fast_2_1_float", "sg_hash_fast_2_2_float",
    "sg_hash_fold_2_1_float", "sg_hash_fold_2_1_uint", "sg_hash_fold_2_2_float", "sg_hash_fold_2_2_uint", "sg_hash_fold_2_3_float", "sg_hash_fold_2_3_uint",
    "sg_hash_fold_3_1_float", "sg_hash_fold_3_1_uint", "sg_hash_fold_3_3_float", "sg_hash_fold_3_3_uint", "sg_ior_to_f0", "sg_linear_to_oklab", "sg_linear_to_srgb", "sg_load_texture2d",
    "sg_load_texture2d_lod", "sg_noise_corners", "sg_noise_row", "sg_normalize_per_pixel", "sg_object_to_world_matrix", "sg_oklab_to_linear", "sg_positive_pow", "sg_safe_normalize", "sg_safe_positive_pow", "sg_sample_texture2d",
    "sg_sample_texture2d_bias", "sg_sample_texture2d_grad", "sg_sample_texture2d_lod", "sg_sample_texture_cube", "sg_sample_texture_cube_bias", "sg_sample_texture_cube_lod", "sg_sampler_state",
    "sg_square", "sg_srgb_to_linear", "sg_tangent_to_world_frame", "sg_tex2d", "sg_tex2d_bias", "sg_tex2d_lod", "sg_texture2d_level_of_detail", "sg_transform_object_to_world",
    "sg_transform_object_to_world_dir", "sg_transform_object_to_world_normal", "sg_transform_world_to_object", "sg_transform_world_to_object_dir", "sg_transform_world_to_object_normal",
    "sg_unpack_normal", "sg_unpack_normal_ag", "sg_unpack_normal_rg_or_ag", "sg_unpack_normal_rgb", "sg_unpack_normal_rgb_no_scale", "sg_unpack_normal_scale", "sg_world_to_object_matrix"};

// A texture property's names in the generated code: its handle and the statics beside it.
constexpr std::string_view kPropertyParts[] = {"", "_sampler", "_texel_size", "_tiling_offset", "_flags", "_gradient"};
bool texture_type(PropertyType t) noexcept { return t == PropertyType::Texture2D || t == PropertyType::Texture2DArray || t == PropertyType::Texture3D || t == PropertyType::Cubemap; }

constexpr std::string_view kRecordReads = "\nreads", kRecordAll = " all", kRecordCuts = " cuts", kRecordMoves = " moves";

template <std::size_t N>
constexpr bool listed(const std::string_view (&names)[N], std::string_view name) noexcept { return std::ranges::find(names, name) != std::end(names); }

bool letter(char c) noexcept { return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_'; }
bool digit(char c) noexcept { return std::isdigit(static_cast<unsigned char>(c)) != 0; }

// bool, int, uint, half, float, double and the minimum precision types, alone, with a width or as a matrix; let and var
bool value_type(std::string_view name) noexcept {
    if (name == "let" || name == "var") return true;
    for (const std::string_view base : {"bool", "int", "uint", "half", "float", "double", "min16float", "min16int", "min16uint", "float16_t", "int16_t", "uint16_t"}) {
        if (!name.starts_with(base)) continue;
        const std::string_view rest = name.substr(base.size());
        const auto order = [&](std::size_t i) { return rest[i] >= '1' && rest[i] <= '4'; };
        if (rest.empty() || (rest.size() == 1 && order(0)) || (rest.size() == 3 && order(0) && rest[1] == 'x' && order(2))) return true;
    }
    return false;
}

struct Token {
    std::string_view text;
    bool name = false;
};
// One declaration of the file scope: a function, a constant, a struct or a macro.
struct Chunk {
    std::string_view name;
    std::vector<Token> tokens;
    std::vector<std::string_view> parameters;  // a macro's
    bool type = false;
};

class Reader {
public:
    Reader(std::string_view code, std::span<const PropertySlot> slots) : code_(code), slots_(slots) { split(tokens_of(code)); }

    CodeReads read(std::string_view function) {
        if (!outside_.empty()) {
            blame(outside_, function);
            reads_.cuts = may_cut_;
        } else if (!follow(function)) blame(function, function);
        return std::move(reads_);
    }

    // One line for a file whose code cannot be told apart, else one per function a node can name, with every name a graph's property may stand for; '+': it moves without one.
    std::string record() {
        if (!outside_.empty()) return std::string(kRecordReads) + std::string(kRecordAll) + (read(std::string_view{}).cuts ? std::string(kRecordCuts) : std::string()) + std::string(kRecordMoves);
        std::set<std::string_view> functions;
        for (const Chunk& c : chunks_) if (c.name.ends_with("_float")) functions.insert(c.name);
        std::string out;
        for (const std::string_view function : functions) {
            seen_.clear();
            names_.clear();
            moves_ = false;
            const CodeReads own = read(function);
            reads_ = {};
            out += std::string(kRecordReads) + word_digest(function);
            if (own.cuts) out += kRecordCuts;
            if (moves_) out += kRecordMoves;
            for (const auto& [name, moves] : names_) out += word_digest(name) + (moves ? "+" : "");
        }
        return out;
    }

private:
    std::vector<Token> tokens_of(std::string_view code) {
        std::vector<Token> out;
        std::vector<int> branches;  // the nesting each open condition began at
        int depth = 0;
        bool line = true;  // only blanks since the line began
        for (std::size_t i = 0; i < code.size();) {
            const char c = code[i];
            const std::string_view rest = code.substr(i);
            if (c == '\n') { line = true; ++i; continue; }
            if (std::isspace(static_cast<unsigned char>(c)) != 0 || c == '\\') { ++i; continue; }
            if (rest.starts_with("//")) { i = std::min(code.find('\n', i), code.size()); continue; }
            if (rest.starts_with("/*")) { const std::size_t end = code.find("*/", i + 2); i = end == std::string_view::npos ? code.size() : end + 2; continue; }
            if (c == '#' && line) {
                std::size_t end = std::min(code.find('\n', i), code.size());
                while (end < code.size() && code[code.find_last_not_of(" \t\r", end - 1)] == '\\') end = std::min(code.find('\n', end + 1), code.size());
                const std::string_view text = code.substr(i, end - i);
                const std::size_t word = std::min(text.find_first_not_of(" \t", 1), text.size());
                directive(text.substr(1));
                // every branch of a condition is read, so one that leaves the nesting other than it found it hides where a function ends
                if (text.substr(word).starts_with("if")) branches.push_back(depth);
                else if (const bool last = text.substr(word).starts_with("endif"); !branches.empty() && (last || text.substr(word).starts_with("el"))) {
                    if (depth != branches.back()) unplaced(text.substr(0, std::min(text.find_first_of(" \t\r/", word), text.size())));
                    if (last) branches.pop_back();
                }
                i = end;
                continue;
            }
            line = false;
            std::size_t end = i + 1;
            if (letter(c)) {
                while (end < code.size() && (letter(code[end]) || digit(code[end]))) ++end;
            } else if (digit(c) || (c == '.' && end < code.size() && digit(code[end]))) {
                // 1.0e-3f and 0x1Fu are one token, the member of 1.xxx is not
                while (end < code.size() && (letter(code[end]) || digit(code[end]) || (code[end] == '.' && (end + 1 == code.size() || !letter(code[end + 1]))) ||
                                             ((code[end] == '+' || code[end] == '-') && (code[end - 1] == 'e' || code[end - 1] == 'E') && !code.substr(i, 2).starts_with("0x")))) ++end;
            } else if (c == '"') {
                while (end < code.size() && code[end] != '"') end += code[end] == '\\' ? 2u : 1u;
                end = std::min(end + 1, code.size());
            }
            out.push_back({code.substr(i, end - i), letter(c)});
            const std::string_view word = out.back().text;
            may_cut_ = may_cut_ || word == "discard" || word == "clip";
            if (word == "{" || word == "(" || word == "[") ++depth;
            if ((word == "}" || word == ")" || word == "]") && --depth < 0) unplaced(word);
            i = end;
        }
        if (depth != 0) unplaced(out.back().text);
        return out;
    }

    void unplaced(std::string_view word) { if (outside_.empty()) outside_ = word; }

    // a macro is a declaration, the branches of a condition are all read, another file is not followed
    void directive(std::string_view text) {
        text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
        if (text.starts_with("include")) { outside_ = text.substr(0, 7); return; }
        if (!text.starts_with("define")) return;
        text.remove_prefix(6);
        text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
        std::size_t end = 0;
        while (end < text.size() && (letter(text[end]) || digit(text[end]))) ++end;
        Chunk c;
        c.name = text.substr(0, end);
        const bool call = end < text.size() && text[end] == '(';
        c.tokens = tokens_of(text.substr(end));
        for (std::size_t i = 0; call && i < c.tokens.size() && c.tokens[i].text != ")"; ++i) if (c.tokens[i].name) c.parameters.push_back(c.tokens[i].text);
        chunks_.push_back(std::move(c));
    }

    void split(const std::vector<Token>& tokens) {
        Chunk c;
        int depth = 0;
        bool named = false;
        const auto close = [&] {
            if (!c.name.empty()) chunks_.push_back(std::move(c));
            c = {};
            named = false;
        };
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const Token& t = tokens[i];
            if (depth == 0 && c.tokens.empty() && t.text == "[") {  // an attribute
                for (int open = 0; i < tokens.size(); ++i) if (tokens[i].text == "[") ++open; else if (tokens[i].text == "]" && --open == 0) break;
                continue;
            }
            if (depth == 0 && t.name && (t.text == "import" || t.text == "extension" || t.text == "namespace" || t.text == "using" || t.text == "__exported")) outside_ = t.text;
            if (depth == 0 && t.text == "operator") outside_ = t.text;  // its uses are signs
            if (depth == 0 && t.text == "static" && std::ranges::none_of(c.tokens, [](const Token& o) { return o.text == "const"; })) {  // a value another function may write
                const auto end = std::find_if(tokens.begin() + static_cast<std::ptrdiff_t>(i), tokens.end(), [](const Token& o) { return o.text == "const" || o.text == "(" || o.text == "=" || o.text == ";"; });
                if (end != tokens.end() && (end->text == "=" || end->text == ";")) outside_ = t.text;
            }
            if (depth == 0 && t.text == "struct") c.type = true;
            if (!named && depth == 0) {
                if (t.text == "<") {  // the arguments of a generic type
                    for (int open = 0; i < tokens.size(); ++i) if (tokens[i].text == "<") ++open; else if (tokens[i].text == ">" && --open == 0) break;
                    continue;
                }
                if (t.name) c.name = t.text;
                else named = true;
            }
            c.tokens.push_back(t);
            if (t.text == "{" || t.text == "(" || t.text == "[") ++depth;
            if (t.text == "}" || t.text == ")" || t.text == "]") --depth;
            if (depth == 0 && (t.text == ";" || (t.text == "}" && (i + 1 >= tokens.size() || tokens[i + 1].text != ";")))) close();
        }
        close();
    }

    void blame(std::string_view name, std::string_view function) {
        if (const auto known = names_.find(name); known != names_.end()) known->second = true;
        else moves_ = true;
        if (!reads_.frame.empty()) return;
        reads_.frame = name;
        reads_.function = function;
        const std::less<const char*> before;
        if (!before(name.data(), code_.data()) && before(name.data(), code_.data() + code_.size()))
            reads_.line = 1 + static_cast<std::size_t>(std::ranges::count(code_.substr(0, static_cast<std::size_t>(name.data() - code_.data())), '\n'));
    }

    // Reads every declaration of that name; false when the code has none.
    bool follow(std::string_view name) {
        bool found = false;
        for (const Chunk& c : chunks_) {
            if (c.name != name) continue;
            found = true;
            if (seen_.insert(&c).second) read(c);
        }
        return found;
    }
    [[nodiscard]] bool own_type(std::string_view name) const { return std::ranges::any_of(chunks_, [&](const Chunk& c) { return c.type && c.name == name; }); }

    bool property(std::string_view name, std::string_view function) {
        names_.try_emplace(name, false);
        for (const PropertySlot& s : slots_) {
            if (!name.starts_with(s.reference)) continue;
            if (!listed(kPropertyParts, name.substr(s.reference.size()))) continue;
            if (s.global) blame(name, function);
            reads_.texture |= texture_type(s.type);
            return true;
        }
        return false;
    }

    void read(const Chunk& c) {
        std::vector<std::pair<std::string_view, int>> locals;
        for (const std::string_view p : c.parameters) locals.emplace_back(p, 0);
        const std::vector<Token>& tokens = c.tokens;
        const auto text = [&](std::size_t i) { return i < tokens.size() ? tokens[i].text : std::string_view{}; };
        int braces = 0, nest = 0, declares = -1;  // the nesting a declaration stands in: a comma there declares the next name
        bool typed = false;
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const Token& t = tokens[i];
            if (!t.name) {
                typed = false;
                if (t.text == "(" || t.text == "[" || t.text == "{") {
                    const std::string_view before = i > 0 ? text(i - 1) : std::string_view{};
                    if (t.text == "[" && (before == "{" || before == "}" || before == ";")) {  // an attribute
                        for (int open = 0; i < tokens.size(); ++i) if (tokens[i].text == "[") ++open; else if (tokens[i].text == "]" && --open == 0) break;
                        continue;
                    }
                    ++nest;
                    if (t.text == "{") ++braces;
                } else if (t.text == ")" || t.text == "]" || t.text == "}") {
                    --nest;
                    if (t.text == "}") {
                        --braces;
                        std::erase_if(locals, [&](const auto& l) { return l.second > braces; });
                    }
                    if (nest < declares) declares = -1;
                } else if (t.text == ";") declares = -1;
                continue;
            }
            if (i > 0 && text(i - 1) == ".") continue;  // a member of a value already placed
            const bool called = text(i + 1) == "(", next_named = i + 1 < tokens.size() && tokens[i + 1].name;
            if (t.text == "discard" || (t.text == "clip" && called)) reads_.cuts = true;
            if (listed(kKeywords, t.text)) continue;
            if (value_type(t.text) || listed(kObjects, t.text)) { typed = next_named; continue; }
            if (own_type(t.text)) { (void)follow(t.text); typed = next_named; continue; }
            if ((t.text == "vector" || t.text == "matrix" || t.text == "Array") && text(i + 1) == "<") {
                for (++i; i < tokens.size() && tokens[i].text != ">"; ++i) {}
                typed = i + 1 < tokens.size() && tokens[i + 1].name;
                continue;
            }
            if (typed || (declares == nest && text(i - 1) == ",")) {
                typed = false;
                declares = nest;
                locals.emplace_back(t.text, braces);
                continue;
            }
            if (t.text == c.name || std::ranges::any_of(locals, [&](const auto& l) { return l.first == t.text; })) continue;
            if (follow(t.text) || (called && (listed(kIntrinsics, t.text) || listed(kStill, noise_hash_name(t.text))))) continue;
            if (property(t.text, c.name)) continue;
            if (!called && t.text.size() > 1 && t.text[0] == 'k' && std::isupper(static_cast<unsigned char>(t.text[1])) != 0) continue;  // a constant of the runtime
            if (called)
                if (const auto uses = node_function_uses(t.text); uses.size() == 1 && uses.front().name == t.text) {
                    const CodeReads own = Reader(uses.front().text, {}).read(t.text);
                    reads_.cuts |= own.cuts;
                    if (own.frame.empty()) continue;
                }
            blame(t.text, c.name);
        }
    }

    std::string_view code_;
    std::span<const PropertySlot> slots_;
    std::vector<Chunk> chunks_;
    std::set<const Chunk*> seen_;
    std::string_view outside_;  // the word that brings code from elsewhere, or after which nothing says what belongs to which function
    bool may_cut_ = false;      // the text holds a discard, wherever it stands
    CodeReads reads_;
    std::map<std::string_view, bool> names_;  // the names a property may stand for, and whether each moves without one
    bool moves_ = false;                      // something else moves
};

// What Reader finds in the code, from the function's line of a record.
CodeReads recorded_reads(std::string_view record, std::string_view function, std::span<const PropertySlot> slots) {
    CodeReads out;
    out.function = function;
    std::string head = std::string(kRecordReads) + word_digest(function);
    std::size_t at = record.find(head);
    if (at == std::string_view::npos) at = record.find(head = std::string(kRecordReads) + std::string(kRecordAll));
    if (at == std::string_view::npos) { out.frame = function; return out; }
    std::string_view line = record.substr(at + head.size());
    line = line.substr(0, line.find('\n'));
    std::map<std::string, const PropertySlot*> properties;
    for (const PropertySlot& s : slots) for (const std::string_view part : kPropertyParts) properties.emplace(word_digest(s.reference + std::string(part)), &s);
    while (!line.empty()) {
        const std::string_view word = line.substr(0, line.find(' ', 1));
        line.remove_prefix(word.size());
        if (word == kRecordCuts) { out.cuts = true; continue; }
        const bool moves = word == kRecordMoves || word.ends_with('+');
        const auto property = properties.find(std::string(word.substr(0, word.size() - (word.ends_with('+') ? 1u : 0u))));
        if (property != properties.end()) out.texture |= texture_type(property->second->type);
        if (property != properties.end() ? property->second->global : moves) out.frame = property != properties.end() ? property->second->reference : std::string("a value of the frame");
    }
    return out;
}

}  // namespace

std::string_view noise_hash_name(std::string_view name) noexcept {
    if (!name.starts_with("sg_hash_")) return name;
    if (name == "sg_hash_legacy_sine_2_1_float" || name == "sg_hash_legacy_mod_2_1_float") return "sg_hash_fast_2_1_float";
    if (name == "sg_hash_legacy_sine_2_2_float") return "sg_hash_fast_2_2_float";
    if (name == "sg_hash_better_sine_2_1_float") return "sg_hash_fold_2_1_float";
    if (name.starts_with("sg_hash_tchou_")) {
        const auto suffix = name.substr(std::string_view("sg_hash_tchou_").size());
        for (const auto current : kStill)
            if (current.starts_with("sg_hash_fold_") && current.substr(std::string_view("sg_hash_fold_").size()) == suffix) return current;
    }
    return name;
}

CodeReads code_reads(std::string_view code, std::string_view function, std::span<const PropertySlot> slots) {
    return code.starts_with(kFunctionRecord) ? recorded_reads(code, function, slots) : Reader(code, slots).read(function);
}
std::string code_reads_record(std::string_view code) { return Reader(code, {}).record(); }
std::span<const std::string_view> still_functions() noexcept { return kStill; }

}  // namespace jage::shadergraph
