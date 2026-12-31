#include "jage/core/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "jage/core/memory.hpp"

namespace jage::core::json {

Value& Value::operator=(const Value& v) {
    if (this == &v) return *this;
    Value copy;  // built aside so copying from a descendant of *this stays valid
    copy.copy_from(v);
    *this = std::move(copy);
    return *this;
}

// Deep copy with an explicit stack of (source, destination) pairs. Destination containers are
// sized before their children are queued, so the queued pointers stay valid.
void Value::copy_from(const Value& src) {
    std::vector<std::pair<const Value*, Value*>> work;
    work.emplace_back(&src, this);
    while (!work.empty()) {
        const auto [from, to] = work.back();
        work.pop_back();
        to->type_ = from->type_;
        to->b_ = from->b_;
        to->i_ = from->i_;
        to->d_ = from->d_;
        to->s_ = from->s_;
        if (from->a_) {
            to->a_ = std::make_unique<Array>(from->a_->size());
            for (std::size_t k = 0; k < from->a_->size(); ++k) work.emplace_back(&(*from->a_)[k], &(*to->a_)[k]);
        }
        if (from->o_) {
            to->o_ = std::make_unique<Object>(from->o_->size());
            for (std::size_t k = 0; k < from->o_->size(); ++k) {
                (*to->o_)[k].first = (*from->o_)[k].first;
                work.emplace_back(&(*from->o_)[k].second, &(*to->o_)[k].second);
            }
        }
    }
}

// Moves every container child of this value into `into`, leaving this value's containers holding
// only scalars (whose destruction needs no recursion).
void Value::detach_nested(std::vector<Value>& into) {
    if (a_)
        for (Value& c : *a_)
            if (c.a_ || c.o_) into.push_back(std::move(c));
    if (o_)
        for (auto& kv : *o_)
            if (kv.second.a_ || kv.second.o_) into.push_back(std::move(kv.second));
}

std::uint64_t Value::held_bytes() const {
    std::uint64_t bytes = 0;
    std::vector<const Value*> pending{this};
    while (!pending.empty()) {
        const Value& v = *pending.back();
        pending.pop_back();
        bytes += core::held_bytes(v.s_);
        if (v.a_) {
            bytes += sizeof(Array) + core::held_bytes(*v.a_);
            for (const Value& c : *v.a_) if (c.a_ || c.o_ || !c.s_.empty()) pending.push_back(&c);
        }
        if (v.o_) {
            bytes += sizeof(Object) + core::held_bytes(*v.o_);
            for (const auto& [key, c] : *v.o_) {
                bytes += core::held_bytes(key);
                if (c.a_ || c.o_ || !c.s_.empty()) pending.push_back(&c);
            }
        }
    }
    return bytes;
}

Value::~Value() {
    if (!a_ && !o_) return;
    std::vector<Value> pending;
    detach_nested(pending);
    while (!pending.empty()) {
        Value v = std::move(pending.back());
        pending.pop_back();
        v.detach_nested(pending);
    }
}

Array& Value::as_array() JAGE_LIFETIMEBOUND {
    if (type_ != Type::Array) {
        *this = Value(Array{});
    }
    return *a_;
}
const Array& Value::as_array() const JAGE_LIFETIMEBOUND {
    static const Array empty;
    return type_ == Type::Array ? *a_ : empty;
}
Object& Value::as_object() JAGE_LIFETIMEBOUND {
    if (type_ != Type::Object) {
        *this = Value(Object{});
    }
    return *o_;
}
const Object& Value::as_object() const JAGE_LIFETIMEBOUND {
    static const Object empty;
    return type_ == Type::Object ? *o_ : empty;
}

const Value* Value::find(std::string_view key) const noexcept JAGE_LIFETIMEBOUND {
    if (type_ != Type::Object) return nullptr;
    for (const auto& [k, v] : *o_)
        if (k == key) return &v;
    return nullptr;
}
Value* Value::find(std::string_view key) noexcept JAGE_LIFETIMEBOUND {
    if (type_ != Type::Object) return nullptr;
    for (auto& [k, v] : *o_)
        if (k == key) return &v;
    return nullptr;
}
Value& Value::set(std::string_view key, Value v) JAGE_LIFETIMEBOUND {
    Object& o = as_object();
    for (auto& [k, existing] : o)
        if (k == key) {
            existing = std::move(v);
            return existing;
        }
    o.emplace_back(std::string(key), std::move(v));
    return o.back().second;
}
bool Value::erase(std::string_view key) {
    if (type_ != Type::Object) return false;
    for (auto it = o_->begin(); it != o_->end(); ++it)
        if (it->first == key) {
            o_->erase(it);
            return true;
        }
    return false;
}

namespace {

struct Parser {
    std::string_view s;
    std::size_t i = 0;
    int line = 1;
    int col = 1;
    ParseError* err;

    bool fail(const char* msg) {
        err->message = msg;
        err->line = line;
        err->column = col;
        return false;
    }
    void advance(std::size_t n = 1) {
        for (std::size_t k = 0; k < n && i < s.size(); ++k, ++i) {
            if (s[i] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
    }
    void skip_ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) advance();
    }
    struct Frame {
        bool is_object = false;
        Array a;
        Object o;
        std::string key;
    };

    // Iterative descent over a heap stack; level N > 256 is refused where the recursive parser did.
    bool parse_document(Value& out) {
        std::vector<Frame> stack;
        Value cur;
        for (;;) {
            // Parse one value; containers push a frame and continue with their first element.
            if (stack.size() > 256) return fail("nesting deeper than 256");
            skip_ws();
            if (i >= s.size()) return fail("unexpected end of input");
            const char c = s[i];
            bool complete = true;
            if (c == '{') {
                advance();
                skip_ws();
                if (i < s.size() && s[i] == '}') {
                    advance();
                    cur = Value(Object{});
                } else {
                    stack.emplace_back().is_object = true;
                    if (!parse_key(stack.back())) return false;
                    complete = false;
                }
            } else if (c == '[') {
                advance();
                skip_ws();
                if (i < s.size() && s[i] == ']') {
                    advance();
                    cur = Value(Array{});
                } else {
                    stack.emplace_back();
                    complete = false;
                }
            } else if (c == '"') {
                std::string str;
                if (!parse_string(str)) return false;
                cur = Value(std::move(str));
            } else if (s.substr(i, 4) == "true") {
                advance(4);
                cur = Value(true);
            } else if (s.substr(i, 5) == "false") {
                advance(5);
                cur = Value(false);
            } else if (s.substr(i, 4) == "null") {
                advance(4);
                cur = Value(nullptr);
            } else if (c == '-' || (c >= '0' && c <= '9')) {
                if (!parse_number(cur)) return false;
            } else {
                return fail("unexpected character");
            }
            if (!complete) continue;
            // A value is finished: attach it to its parent and either close parents or read the next element.
            for (;;) {
                if (stack.empty()) {
                    out = std::move(cur);
                    return true;
                }
                Frame& f = stack.back();
                if (f.is_object) f.o.emplace_back(std::move(f.key), std::move(cur));
                else f.a.push_back(std::move(cur));
                skip_ws();
                if (i >= s.size()) return fail(f.is_object ? "unterminated object" : "unterminated array");
                if (s[i] == ',') {
                    advance();
                    if (f.is_object && !parse_key(f)) return false;
                    break;  // next element
                }
                if (s[i] == (f.is_object ? '}' : ']')) {
                    advance();
                    cur = f.is_object ? Value(std::move(f.o)) : Value(std::move(f.a));
                    stack.pop_back();
                    continue;
                }
                return fail(f.is_object ? "expected ',' or '}'" : "expected ',' or ']'");
            }
        }
    }
    // Reads `"key" :` of an object member into the frame.
    bool parse_key(Frame& f) {
        skip_ws();
        if (i >= s.size() || s[i] != '"') return fail("expected object key");
        f.key.clear();
        if (!parse_string(f.key)) return false;
        skip_ws();
        if (i >= s.size() || s[i] != ':') return fail("expected ':'");
        advance();
        return true;
    }
    bool parse_number(Value& out) {
        const std::size_t start = i;
        bool is_double = false;
        if (s[i] == '-') advance();
        while (i < s.size()) {
            const char c = s[i];
            if (c >= '0' && c <= '9') advance();
            else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') { is_double = true; advance(); }
            else break;
        }
        const std::string_view tok = s.substr(start, i - start);
        if (!is_double) {
            std::int64_t v = 0;
            const auto r = std::from_chars(tok.data(), tok.data() + tok.size(), v);
            if (r.ec == std::errc() && r.ptr == tok.data() + tok.size()) { out = Value(v); return true; }
            std::uint64_t u = 0;  // up to 2^64 - 1 exact: a U64's digits
            const auto ru = std::from_chars(tok.data(), tok.data() + tok.size(), u);
            if (ru.ec == std::errc() && ru.ptr == tok.data() + tok.size()) { out = Value::unsigned_literal(u); return true; }
        }
        double d = 0;
        if (!parse_double(tok, d)) return fail("malformed number");
        out = Value(d);
        return true;
    }
    static bool parse_double(std::string_view tok, double& d) {
#if defined(__APPLE__)
        // Floating-point from_chars needs macOS 26.
        char buf[64];
        std::string long_token;
        const char* text = buf;
        if (tok.size() < sizeof buf) {
            std::memcpy(buf, tok.data(), tok.size());
            buf[tok.size()] = 0;
        } else {
            long_token.assign(tok);
            text = long_token.c_str();
        }
        char* end = nullptr;
        d = strtod_l(text, &end, nullptr);
        if (end != text + tok.size()) return false;
#else
        const auto r = std::from_chars(tok.data(), tok.data() + tok.size(), d);
        if (r.ec != std::errc() || r.ptr != tok.data() + tok.size()) return false;
#endif
        if (!std::isfinite(d)) return false;
        return d != 0.0 || tok.substr(0, tok.find_first_of("eE")).find_first_of("123456789") == std::string_view::npos;
    }
    static void append_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else { out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    }
    bool parse_hex4(std::uint32_t& v) {
        if (i + 4 > s.size()) return fail("truncated \\u escape");
        v = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = s[i];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return fail("bad hex digit in \\u escape");
            advance();
        }
        return true;
    }
    bool parse_string(std::string& out) {
        advance();  // opening quote
        while (i < s.size()) {
            const char c = s[i];
            if (c == '"') { advance(); return true; }
            if (c == '\\') {
                advance();
                if (i >= s.size()) return fail("truncated escape");
                const char e = s[i];
                advance();
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        std::uint32_t cp = 0;
                        if (!parse_hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (s.substr(i, 2) != "\\u") return fail("lone high surrogate");
                            advance(2);
                            std::uint32_t lo = 0;
                            if (!parse_hex4(lo)) return false;
                            if (lo < 0xDC00 || lo > 0xDFFF) return fail("bad low surrogate");
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: return fail("unknown escape");
                }
                continue;
            }
            if (static_cast<unsigned char>(c) < 0x20) return fail("control character in string");
            out += c;
            advance();
        }
        return fail("unterminated string");
    }
};

}  // namespace

void append_string(std::string& out, std::string_view s) {
    out += '"';
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
}

void append_number(std::string& out, double d) {
    if (!std::isfinite(d)) { out += "null"; return; }
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof buf, d);
    const std::string_view digits(buf, static_cast<std::size_t>(r.ptr - buf));
    out += digits;
    if (digits.find_first_of(".eEn") == std::string_view::npos) out += ".0";  // keep the double form on round trip
}

namespace {

void write_scalar(std::string& out, const Value& v) {
    switch (v.type()) {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += v.as_bool() ? "true" : "false"; break;
        case Type::Int: {
            char buf[32];
            const auto r = v.is_unsigned_int() ? std::to_chars(buf, buf + sizeof buf, v.as_uint()) : std::to_chars(buf, buf + sizeof buf, v.as_int());
            out.append(buf, r.ptr);
            break;
        }
        case Type::Double: append_number(out, v.as_double()); break;
        case Type::String: append_string(out, v.as_string()); break;
        case Type::Array:
        case Type::Object: break;
    }
}

// Iterative pretty writer: one heap frame per open container (the container and the index of the
// next element), indentation is 2 spaces per open container.
void write_value(std::string& out, const Value& root, bool compact) {
    struct Frame {
        const Value* v;
        std::size_t next;
    };
    std::vector<Frame> stack;
    // Writes a value; a non-empty container opens a frame and its elements are written by the loop.
    const auto begin = [&](const Value& v) {
        if (v.type() == Type::Array) {
            if (v.as_array().empty()) { out += "[]"; return; }
            out += compact ? "[" : "[\n";
            stack.push_back({&v, 0});
        } else if (v.type() == Type::Object) {
            if (v.as_object().empty()) { out += "{}"; return; }
            out += compact ? "{" : "{\n";
            stack.push_back({&v, 0});
        } else {
            write_scalar(out, v);
        }
    };
    begin(root);
    while (!stack.empty()) {
        const Frame f = stack.back();
        const bool is_array = f.v->type() == Type::Array;
        const std::size_t count = is_array ? f.v->as_array().size() : f.v->as_object().size();
        if (f.next > 0 && f.next < count) out += compact ? "," : ",\n";  // after the element just finished
        else if (f.next > 0 && !compact) out += "\n";
        if (f.next == count) {
            stack.pop_back();
            if (!compact) out.append(stack.size() * 2, ' ');
            out += is_array ? ']' : '}';
            continue;
        }
        stack.back().next = f.next + 1;
        if (!compact) out.append(stack.size() * 2, ' ');
        if (is_array) {
            begin(f.v->as_array()[f.next]);
        } else {
            const auto& member = f.v->as_object()[f.next];
            append_string(out, member.first);
            out += compact ? ":" : ": ";
            begin(member.second);
        }
    }
}

}  // namespace

bool read_leading_number(std::string_view text, double& out, std::size_t& used) {
    std::size_t n = 0;
    while (n < text.size() && n < 64 && std::string_view("+-0123456789.eE").find(text[n]) != std::string_view::npos) ++n;
    for (; n > 0; --n)
        if (read_number(text.substr(0, n), out)) { used = n; return true; }
    used = 0;
    return false;
}

bool read_number(std::string_view text, double& out) {
    // the same answer on every platform: one leading '+' allowed, at most 63 characters, no underflow to 0
    if (!text.empty() && text[0] == '+') text.remove_prefix(1);
    if (text.empty() || text.size() > 63 || text[0] == '+' || text.find_first_not_of("+-.0123456789eE") != std::string_view::npos) return false;
    double d = 0;
    if (!Parser::parse_double(text, d)) return false;
    out = d;
    return true;
}

bool parse(std::string_view text, Value& out, ParseError& error) {
    Parser p{text, 0, 1, 1, &error};
    if (!p.parse_document(out)) return false;
    p.skip_ws();
    if (p.i != text.size()) return p.fail("trailing characters after the document");
    return true;
}

namespace {
template <class T>
std::string shortest(T v) {
    char buf[64];
    const double a = std::fabs(static_cast<double>(v));
    const auto r = a == 0 || (a >= 1e-6 && a < 1e15) ? std::to_chars(buf, buf + sizeof buf, v, std::chars_format::fixed) : std::to_chars(buf, buf + sizeof buf, v);
    return std::string(buf, r.ptr);
}
}  // namespace

std::string shortest_number(double v) { return shortest(v); }
std::string shortest_number(float v) { return shortest(v); }

std::string write(const Value& v) {
    std::string out;
    write_value(out, v, false);
    out += '\n';
    return out;
}

std::string write_line(const Value& v) {
    std::string out;
    write_value(out, v, true);
    out += '\n';
    return out;
}

}  // namespace jage::core::json
