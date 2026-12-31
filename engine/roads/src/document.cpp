#include "detail.hpp"

#include <array>
#include <type_traits>

#include "jage/core/hash.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/process.hpp"

namespace jage::roads {
using namespace detail;
namespace {

std::string code(char letter, std::uint64_t bits) {
    std::string result(11, letter);
    for (std::size_t i = 1; i < result.size(); ++i, bits >>= 5)
        result[i] = "0123456789abcdefghjkmnpqrstvwxyz"[bits & 31];
    return result;
}

// An empty context keeps the whole extension opaque, including objects inside arrays.
Text field_context(Text parent, Text name) {
    if (parent.empty()) return {};
    if (parent == "network")
        return name == "base" || std::find(std::begin(lists),std::end(lists),name) != std::end(lists) ? name : Text{};
    if (parent == "edits" && one(name,{"set","was"})) return "change";
    if (parent == "change" && one(name,{"at","y","lift","dir","l","r","from","to","points","set",
                                        "row","turn","shape","needs","offset","line","round","corners","kerb","strip","width","run"})) return name;
    if (parent == "nodes" && one(name,{"at","y","lift","set"})) return name;
    if (parent == "ways" && one(name,{"from","to","points"})) return name;
    if (parent == "points" && one(name,{"at","y","lift","dir","l","r"})) return name;
    if (one(parent,{"from","to"}) && one(name,{"at","taper","run"})) return name;
    if (parent == "stretches" && one(name,{"from","to","set","kerb","strip"})) return name;
    if (parent == "things" && one(name,{"at","turn","row","shape","needs","offset","lift"})) return name;
    if (parent == "row" && one(name,{"from","every","pair"})) return name;
    if (parent == "shape" && one(name,{"round","box","line"})) return name;
    if (parent == "needs" && one(name,{"clear","lane"})) return name;
    if (parent == "fields" && one(name,{"line","round"})) return name;
    if (parent == "areas" && name == "corners") return name;
    if (parent == "corners") return parent;
    if (one(parent,{"kind","set"}) && one(name,{"strips","rounding","minRadius","corner","cut","wall","bridge","tunnel"})) return name;
    if (parent == "set" && one(name,{"left","right","thick","across","apron"})) return name;
    if (parent == "strips" && one(name,{"width","height"})) return name;
    if (one(parent,{"from","to"}) && name == "points") return "edge";
    if (parent == "edge" && one(name,{"at","height"})) return name;
    if (parent == "crossings" && one(name,{"line","width","kerb","run"})) return name;
    if (parent == "kerb" && one(name,{"height","run"})) return name;
    if (parent == "strip" && one(name,{"left","right"})) return name;
    return {};
}

void append(std::string& out, const Value& v, Text key, bool layout, int depth) {
    if (array(v)) {
        const bool lines = layout && ((depth == 1 && key != "base") || (depth == 3 && one(key,{"points","edge"})));
        out += '[';
        bool first = true;
        for (const auto& x : v.as_array()) {
            if (!first) out += ',';
            if (lines) out += depth == 1 ? "\n " : "\n  ";
            append(out, x, key, layout, depth + 1);
            first = false;
        }
        if (lines && !first) out += depth == 1 ? "\n" : "\n ";
        out += ']';
    } else if (object(v)) {
        constexpr Text order[] = {"format","version","base","nodes","ways","stretches","things","crossings","fields","areas","edits",
            "id","name","kind","on","from","to","side","at","join","taper","y","lift","dir","l","r","as","set","was",
            "drop","row","every","pair","part","tag","turn","shape","needs","does","line","holds","corners","waits","points"};
        using Pair = Object::value_type;
        std::vector<std::pair<std::size_t, const Pair*>> members;
        members.reserve(v.as_object().size());
        for (const auto& field : v.as_object()) {
            const auto rank = std::find(std::begin(order), std::end(order), field.first) - std::begin(order);
            members.emplace_back(static_cast<std::size_t>(rank), &field);
        }
        std::sort(members.begin(), members.end(), [](const auto& a, const auto& b) {
            return a.first == b.first ? a.second->first < b.second->first : a.first < b.first;
        });
        out += '{';
        bool first = true;
        for (const auto& member : members) {
            const auto& [name, value] = *member.second;
            if (!first) out += ',';
            if (layout && depth == 0 && member.first >= 3) out += '\n';
            append_string(out, name);
            out += ':';
            append(out, value, field_context(key,name), layout, depth + 1);
            first = false;
        }
        out += '}';
    } else if (v.is_number() && one(key, {"at","y","lift","offset","dir","l","r","every","pair","turn","taper","round","box",
                   "clear","lane","line","corners","height","width","across","apron","thick","left","right","rounding",
                   "kerb","run","minRadius","corner","cut","wall","bridge","tunnel"})) out += decimal(v.as_double());
    else if (string(v) && one(key, {"at","from","to"}) && v.as_string().find_first_of("+-") != std::string::npos) {
        const auto place = parse_place(v.as_string());
        append_string(out, place ? write_place(*place) : v.as_string());
    } else if (string(v)) append_string(out, v.as_string());
    else if (v.type() == Type::Double) out += shortest_number(v.as_double());
    else {
        out += write_line(v);
        out.pop_back();
    }
}

template<class T>
std::uint64_t cost(const std::vector<T>& list) {
    auto bytes = core::held_bytes(list);
    for (const auto& x : list) {
        if constexpr (std::is_same_v<T, Value>) bytes += x.held_bytes();
        else if constexpr (std::is_same_v<T, std::string>) bytes += core::held_bytes(x);
        else bytes += core::held_bytes(x.first) + x.second.held_bytes();
    }
    return bytes;
}
}  // namespace

std::string hand_id(char letter) {
    std::array<std::uint8_t, 8> bytes{};
    if (!identifier(Text(&letter, 1)) || !platform::secure_random(bytes)) return {};
    return code(letter, core::xxh64(bytes.data(), bytes.size()));
}

std::string survey_id(char letter, Text source, std::uint64_t number_id, std::uint32_t part) {
    if (letter != 'q' && letter != 'k') return {};
    const std::string key = std::string(source) + ":" + std::to_string(number_id) + ":" + std::to_string(part);
    return code(letter, core::xxh64(key.data(), key.size()));
}

std::optional<Place> parse_place(Text text) {
    const auto sign = text.find_first_of("+-");
    const auto id = text.substr(0, sign);
    if (!identifier(id)) return {};
    double offset = 0;
    if (sign != Text::npos) {
        const auto digits = text.substr(sign + 1);
        if (digits.empty() || digits.find_first_not_of("0123456789.") != Text::npos ||
            !read_number(digits, offset) || std::abs(offset) > 1e8) return {};
        if (text[sign] == '-') offset = -offset;
    }
    return Place{std::string(id), offset};
}

std::string write_place(const Place& place) {
    if (std::abs(place.offset) < 0.0005) return place.point;
    return place.point + (place.offset > 0 ? "+" : "") + decimal(place.offset);
}

std::uint64_t Document::held_bytes() const {
    auto bytes = sizeof(*this) + cost(base) + core::held_bytes(ways) + cost(nodes) + cost(stretches) +
                 cost(things) + cost(crossings) + cost(fields) + cost(areas) + cost(edits) + cost(extra);
    for (const auto& w : ways) {
        bytes += core::held_bytes(w.id) + core::held_bytes(w.name) + core::held_bytes(w.kind) +
                 w.from.held_bytes() + w.to.held_bytes() + core::held_bytes(w.points) + cost(w.extra);
        for (const auto& p : w.points) bytes += core::held_bytes(p.id) + cost(p.extra);
    }
    return bytes;
}

std::string detail::compact(const Value& value, Text context) {
    std::string result;
    append(result, value, context, false, 0);
    return result;
}

Value detail::encode(const Document& d) {
    Value root(d.extra);
    root.set("format", "jage-network");
    root.set("version", 1);
    auto files = d.base;
    std::sort(files.begin(), files.end());
    root.set("base", Array(files.begin(), files.end()));
    Array ways;
    ways.reserve(d.ways.size());
    for (const auto& w : d.ways) {
        Value row(w.extra);
        row.set("id", w.id);
        if (!w.name.empty()) row.set("name", w.name);
        row.set("kind", w.kind);
        row.set("from", w.from);
        row.set("to", w.to);
        Array points;
        points.reserve(w.points.size());
        for (const auto& p : w.points) {
            Value value(p.extra);
            value.set("id", p.id);
            value.set("at", Array{p.at.x, p.at.z});
            if (p.y) value.set("y", *p.y);
            if (p.lift) value.set("lift", *p.lift);
            if (p.dir) value.set("dir", *p.dir);
            if (p.l) value.set("l", *p.l);
            if (p.r) value.set("r", *p.r);
            points.push_back(std::move(value));
        }
        row.set("points", std::move(points));
        ways.push_back(std::move(row));
    }
    root.set("nodes", d.nodes);
    root.set("ways", std::move(ways));
    root.set("stretches", d.stretches);
    root.set("things", d.things);
    root.set("crossings", d.crossings);
    root.set("fields", d.fields);
    root.set("areas", d.areas);
    root.set("edits", d.edits);
    for (Text key : lists) {
        auto& list = root.find(key)->as_array();
        const Text id = key == "edits" ? "on" : "id";
        std::stable_sort(list.begin(), list.end(), [id](const Value& a, const Value& b) { return str(a,id) < str(b,id); });
    }
    return root;
}

std::string write(const Document& document) {
    JAGE_PROFILE_ZONE("roads.write", "roads");
    std::string result;
    auto root = encode(document);
    if (document.crossings.empty()) root.erase("crossings");
    append(result, root, "network", true, 0);
    result += '\n';
    return result;
}

bool read(Text text, Document& out, Problems& problems, Kinds kinds) {
    JAGE_PROFILE_ZONE("roads.read", "roads");
    out = {};
    Value root;
    return parse_file(text, "jage-network", root, problems) && decode(root, out, problems, kinds);
}

bool check(const Document& document, Problems& problems, Kinds kinds, const ModelLookup& present) {
    const auto before = problems.size();
    Document copy;
    decode(encode(document),copy,problems,kinds);
    check_features(copy,kinds,problems,present);
    return !failed(problems,before);
}

}  // namespace jage::roads
