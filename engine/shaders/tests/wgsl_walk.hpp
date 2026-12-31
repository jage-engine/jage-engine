#pragma once
// A software adapter's loop analysis on a WGSL text: the entry's blocks with every call inlined, and for each loop the walk of
// SwiftShader's Function::ExistsPath, which queues a block once for each arrival before its first expansion (manual 07, "Texture slots").
#include <algorithm>
#include <cstddef>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jage::shaders::test {

struct WgslLoopWalk {
    double worst = 0.0;          // the most blocks one loop's walk queues
    std::string worst_function{};  // the function that holds that loop
    std::size_t loops = 0;       // the loops of the inlined entry
    std::size_t blocks = 0;      // its blocks
    std::size_t reads = 0;       // its texture reads (sample, load, gather, dimensions) with every call inlined
    std::map<std::string, double> by_function{};  // each function's most queued blocks of one of its loops
    std::string error{};         // a text the walk does not understand: no entry, an unbalanced block, a recursion, too many blocks
};

namespace wgsl_detail {

inline bool id_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

inline std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

inline bool starts_word(std::string_view s, std::string_view word) { return s.starts_with(word) && (s.size() == word.size() || !id_char(s[word.size()])); }

struct Node {
    enum class Kind { Line, If, Cases, Loop, Block } kind = Kind::Line;
    std::string_view text;            // the statement, or the header with its condition
    std::vector<Node> first, second;  // If: then and else; Loop and Block: the body
    std::vector<std::vector<Node>> cases;
};

constexpr std::size_t kMaxBlocks = 4000000;

struct Walker {
    std::vector<std::string_view> lines;
    std::map<std::string, std::pair<std::size_t, std::size_t>, std::less<>> spans;  // a function's body: its "{" and "}" lines
    std::map<std::string, std::vector<Node>, std::less<>> bodies;
    std::map<std::string, int, std::less<>> kind;  // 0 open, 1 branches, 2 straight
    std::vector<std::vector<int>> outs;
    std::vector<std::string_view> owner;  // the function a loop header was inlined from
    std::vector<std::pair<int, int>> loop_blocks;  // header and merge of each loop
    WgslLoopWalk out;

    std::vector<Node> parse_block(std::size_t& i, std::size_t end) {
        std::vector<Node> list;
        if (i >= end || lines[i] != "{") { out.error = "a block does not open at line " + std::to_string(i + 1); return list; }
        ++i;
        while (i < end && lines[i] != "}" && out.error.empty()) list.push_back(parse_statement(i, end));
        if (i >= end) { out.error = "a block does not close"; return list; }
        ++i;
        return list;
    }

    Node parse_statement(std::size_t& i, std::size_t end) {
        Node n;
        const std::string_view s = lines[i];
        n.text = s;
        if (s == "{") {
            n.kind = Node::Kind::Block;
            n.first = parse_block(i, end);
        } else if (starts_word(s, "if") && s.size() > 2 && (s[2] == '(' || s[2] == ' ')) {
            n.kind = Node::Kind::If;
            ++i;
            n.first = parse_block(i, end);
            if (i < end && lines[i] == "else") {
                ++i;
                n.second = parse_block(i, end);
            } else if (i < end && lines[i].starts_with("else if")) {
                lines[i] = trim(lines[i].substr(5));
                n.second.push_back(parse_statement(i, end));
            }
        } else if (starts_word(s, "switch")) {
            n.kind = Node::Kind::Cases;
            ++i;
            if (i >= end || lines[i] != "{") { out.error = "a switch does not open at line " + std::to_string(i + 1); return n; }
            ++i;
            while (i < end && lines[i] != "}" && out.error.empty()) {
                if (starts_word(lines[i], "case") || starts_word(lines[i], "default")) { ++i; continue; }
                n.cases.push_back(parse_block(i, end));
            }
            ++i;
        } else if (starts_word(s, "loop") || starts_word(s, "for") || starts_word(s, "while")) {
            n.kind = Node::Kind::Loop;
            ++i;
            n.first = parse_block(i, end);
        } else if (starts_word(s, "continuing")) {
            n.kind = Node::Kind::Block;
            ++i;
            n.first = parse_block(i, end);
        } else {
            ++i;
        }
        return n;
    }

    const std::vector<Node>& body(std::string_view name) {
        if (const auto it = bodies.find(name); it != bodies.end()) return it->second;
        const auto span = spans.find(name)->second;
        std::size_t i = span.first;
        std::vector<Node> b = parse_block(i, span.second + 1);
        return bodies.emplace(std::string(name), std::move(b)).first->second;
    }

    template <typename Visit>
    static void each_call(std::string_view s, Visit&& visit) {
        for (std::size_t at = 0; at < s.size(); ++at) {
            if (s[at] != '(' || at == 0 || !id_char(s[at - 1])) continue;
            std::size_t begin = at;
            while (begin > 0 && id_char(s[begin - 1])) --begin;
            visit(s.substr(begin, at - begin));
        }
    }

    // A line keeps its block unless it calls a function that branches.
    int line_kind(std::string_view s) {
        int k = 2;
        each_call(s, [&](std::string_view name) { if (spans.contains(name)) k = std::min(k, function_kind(name)); });
        return k;
    }

    int list_kind(const std::vector<Node>& list) {
        int k = 2;
        for (const Node& n : list) {
            if (n.kind != Node::Kind::Line) return 1;
            if (starts_word(n.text, "break") || starts_word(n.text, "continue") || starts_word(n.text, "discard")) return 1;
            k = std::min(k, line_kind(n.text));
        }
        return k;
    }

    int function_kind(std::string_view name) {
        const auto it = kind.find(name);
        if (it != kind.end()) {
            if (it->second == 0) out.error = "the call graph recurses through " + std::string(name);
            return it->second == 0 ? 1 : it->second;
        }
        kind[std::string(name)] = 0;
        const std::vector<Node>& b = body(name);
        int k = list_kind(b);
        // a return before the last statement is a branch of the inlined code
        for (std::size_t i = 0; i + 1 < b.size() && k > 1; ++i)
            if (b[i].kind == Node::Kind::Line && starts_word(b[i].text, "return")) k = 1;
        kind[std::string(name)] = k;
        return k;
    }

    int block() {
        if (outs.size() >= kMaxBlocks) { out.error = "the inlined entry has more than " + std::to_string(kMaxBlocks) + " blocks"; return 0; }
        outs.emplace_back();
        owner.emplace_back();
        return static_cast<int>(outs.size() - 1);
    }
    void edge(int from, int to) { if (from >= 0 && to >= 0) outs[static_cast<std::size_t>(from)].push_back(to); }

    struct Ctx { int ret = -1, brk = -1, cont = -1; std::string_view function; };

    // The calls of a line that branch, inlined in order: control continues at the returned block.
    int calls(std::string_view s, int cur) {
        each_call(s, [&](std::string_view name) {
            if (cur < 0 || !out.error.empty() || !spans.contains(name) || function_kind(name) != 1) return;
            const int exit = block();
            const Ctx inner{exit, -1, -1, spans.find(name)->first};
            edge(build(body(name), cur, inner), exit);
            cur = exit;
        });
        return cur;
    }

    int build(const std::vector<Node>& list, int cur, const Ctx& ctx) {
        for (const Node& n : list) {
            if (cur < 0 || !out.error.empty()) return -1;
            cur = build_node(n, cur, ctx);
        }
        return cur;
    }

    int build_node(const Node& n, int cur, const Ctx& ctx) {
        switch (n.kind) {
            case Node::Kind::Line: {
                cur = calls(n.text, cur);
                if (starts_word(n.text, "return") || starts_word(n.text, "discard")) { edge(cur, ctx.ret); return -1; }
                if (starts_word(n.text, "break")) { edge(cur, ctx.brk); return -1; }
                if (starts_word(n.text, "continue")) { edge(cur, ctx.cont); return -1; }
                return cur;
            }
            case Node::Kind::Block: return build(n.first, cur, ctx);
            case Node::Kind::If: {
                // every branch keeps its blocks: no if-conversion turns them into selects before the walk (measured, manual 07)
                cur = calls(n.text, cur);
                const int merge = block();
                const int t = block();
                edge(cur, t);
                edge(build(n.first, t, ctx), merge);
                if (n.second.empty()) {
                    edge(cur, merge);
                } else {
                    const int e = block();
                    edge(cur, e);
                    edge(build(n.second, e, ctx), merge);
                }
                return merge;
            }
            case Node::Kind::Cases: {
                cur = calls(n.text, cur);
                const int merge = block();
                Ctx inner = ctx;
                inner.brk = merge;
                for (const std::vector<Node>& c : n.cases) {
                    const int b = block();
                    edge(cur, b);
                    edge(build(c, b, inner), merge);
                }
                if (n.cases.empty()) edge(cur, merge);
                return merge;
            }
            case Node::Kind::Loop: {
                const int header = block(), merge = block(), cont = block(), first = block();
                owner[static_cast<std::size_t>(header)] = ctx.function;
                edge(cur, header);
                edge(header, first);
                loop_blocks.emplace_back(header, merge);
                Ctx inner = ctx;
                inner.brk = merge;
                inner.cont = cont;
                edge(build(n.first, first, inner), cont);
                edge(cont, header);
                return merge;
            }
        }
        return cur;
    }

    // Function::ExistsPath(header, ..., merge) without its early answer: the blocks it queues, the arrivals of one wave counted together;
    // the adapter's order of a block's successors is unknown, so both orders are walked and the larger count holds
    double walk(int header, int merge) const { return std::max(walk_in(header, merge, false), walk_in(header, merge, true)); }
    double walk_in(int header, int merge, bool reversed) const {
        std::vector<char> seen(outs.size(), 0);
        seen[static_cast<std::size_t>(merge)] = 1;
        std::deque<std::pair<int, double>> pending;
        pending.emplace_back(header, 1.0);
        double queued = 1.0;
        while (!pending.empty()) {
            const auto [id, n] = pending.front();
            pending.pop_front();
            const std::vector<int>& next = outs[static_cast<std::size_t>(id)];
            for (std::size_t k = 0; k < next.size(); ++k) {
                const int o = next[reversed ? next.size() - 1 - k : k];
                if (seen[static_cast<std::size_t>(o)] != 0) continue;
                if (!pending.empty() && pending.back().first == o) pending.back().second += n;
                else pending.emplace_back(o, n);
                queued += n;
            }
            seen[static_cast<std::size_t>(id)] = 1;
            if (queued > 1e30) break;
        }
        return queued;
    }
};

}  // namespace wgsl_detail

// Slang's WGSL layout: a function is a line "fn <name>(...)" at column 0, "{" on the next line, its body up to "}" at column 0, one
// statement or brace a line; the entry is the function after the line of its stage attribute.
inline WgslLoopWalk wgsl_loop_walk(std::string_view text) {
    wgsl_detail::Walker w;
    std::vector<std::string_view> raw;
    for (std::size_t b = 0; b < text.size();) {
        const std::size_t e = text.find('\n', b);
        raw.push_back(text.substr(b, e == std::string_view::npos ? std::string_view::npos : e - b));
        if (e == std::string_view::npos) break;
        b = e + 1;
    }
    std::string entry;
    bool stage = false;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const std::string_view h = raw[i];
        if (h.starts_with("@fragment") || h.starts_with("@vertex") || h.starts_with("@compute")) stage = true;
        if (!h.starts_with("fn ") || i + 1 >= raw.size() || wgsl_detail::trim(raw[i + 1]) != "{") continue;
        const std::size_t open = h.find('(');
        if (open == std::string_view::npos) continue;
        const std::string name(wgsl_detail::trim(h.substr(3, open - 3)));
        std::size_t j = i + 1;
        while (j < raw.size() && raw[j] != "}") ++j;
        w.spans[name] = {i + 1, j};
        if (stage && entry.empty()) entry = name;
        stage = false;
        i = j;
    }
    for (const std::string_view l : raw) w.lines.push_back(wgsl_detail::trim(l));
    if (entry.empty()) return WgslLoopWalk{.error = "the text has no entry function"};
    std::map<std::string, std::size_t, std::less<>> reads;
    const auto reads_of = [&](const auto& self, const std::string& name, int depth) -> std::size_t {
        if (const auto it = reads.find(name); it != reads.end()) return it->second;
        if (depth > 64) return 0;
        std::size_t n = 0;
        const auto span = w.spans.find(name)->second;
        for (std::size_t i = span.first; i < span.second; ++i)
            wgsl_detail::Walker::each_call(w.lines[i], [&](std::string_view call) {
                if (call.starts_with("textureSample") || call.starts_with("textureGather") || call == "textureLoad" || call == "textureDimensions") ++n;
                else if (call != name && w.spans.contains(call)) n += self(self, std::string(call), depth + 1);
            });
        return reads.emplace(name, n).first->second;
    };
    const std::size_t entry_reads = reads_of(reads_of, entry, 0);
    const int start = w.block(), exit = w.block();
    const wgsl_detail::Walker::Ctx ctx{exit, -1, -1, w.spans.find(entry)->first};
    w.edge(w.build(w.body(entry), start, ctx), exit);
    w.out.blocks = w.outs.size();
    w.out.reads = entry_reads;
    if (!w.out.error.empty()) return w.out;
    for (const auto& [header, merge] : w.loop_blocks) {
        const double q = w.walk(header, merge);
        const std::string f(w.owner[static_cast<std::size_t>(header)]);
        ++w.out.loops;
        w.out.by_function[f] = std::max(w.out.by_function[f], q);
        if (q > w.out.worst) { w.out.worst = q; w.out.worst_function = f; }
    }
    return w.out;
}

}  // namespace jage::shaders::test
