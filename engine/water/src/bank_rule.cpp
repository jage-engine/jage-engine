#include "jage/water/bank.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/hash.hpp"

namespace jage::water {
namespace {
using namespace core::json;

bool number(const Value& v, float& f, double lo, double hi) {
    if (!v.is_number() || !(v.as_double() >= lo && v.as_double() <= hi)) return false;
    f = static_cast<float>(v.as_double());
    return true;
}
bool whole(const Value& v, std::uint32_t& n, std::uint32_t hi) {
    if (v.type() != Type::Int || v.as_uint() > hi) return false;
    n = static_cast<std::uint32_t>(v.as_uint());
    return true;
}
bool range(const Value& v, float& a, float& b, double lo, double hi) {
    return v.type() == Type::Array && v.as_array().size() == 2 && number(v.as_array()[0], a, lo, hi) && number(v.as_array()[1], b, lo, hi) && a <= b;
}
bool model_name(std::string_view path) {
    return path == "round" || path == "broken" || path == "block" ||
           (path.starts_with("prefabs/") && path.size() > 8 && path.find("..") == std::string_view::npos && path.find_first_of("\\:") == std::string_view::npos);
}
bool field(BankBand& b, const std::string& k, const Value& v) {
    if (k == "distance") return range(v, b.from, b.to, -40, 40);
    if (k == "scale") return range(v, b.small, b.large, 0.01, 20);
    if (k == "slope") return range(v, b.low, b.high, 0, 90);
    if (k == "density") return number(v, b.density, 0, 1);
    if (k == "fade") return number(v, b.fade, 0, 10);
    if (k == "spacing") return number(v, b.spacing, 0.1, 50);
    if (k == "sink") return number(v, b.sink, 0, 5);
    if (k == "seed") return whole(v, b.seed, UINT32_MAX);
    if (k == "plant") { b.plant = v.as_string(); return !b.plant.empty(); }
    if (k == "layer") { b.layer = v.as_string(); return !b.layer.empty(); }
    if (k == "bend") {
        if (v.as_string() == "inner") b.bend = Bend::Inner;
        else if (v.as_string() == "outer") b.bend = Bend::Outer;
        else if (v.as_string() != "any") return false;
        return true;
    }
    if (k != "prefabs" || v.type() != Type::Array || v.as_array().size() > 64) return false;
    for (const auto& p : v.as_array()) {
        const auto& path = p.as_string();
        if (!model_name(path)) return false;
        b.prefabs.push_back(path);
    }
    return !b.prefabs.empty();
}
}  // namespace

bool bank_name(std::string_view name) {
    return !name.empty() && name.size() <= 80 && name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == std::string_view::npos;
}

std::string bank_preset(std::string_view name) {
    const bool mountain = name == "mountain-stream", meadow = name == "meadow-river", quay = name == "built-quay";
    if (!mountain && !meadow && !quay && name != "lake-shore") return {};
    Array bands;
    const auto stone = [&](const char* shape, double from, double to, double gap, double density, double a, double b, double sink, const char* bend, int slope) {
        bands.emplace_back(Object{{"prefabs", Array{shape}}, {"distance", Array{from, to}}, {"spacing", gap}, {"density", density},
            {"scale", Array{a, b}}, {"sink", sink}, {"fade", (to - from) * 0.26}, {"bend", bend}, {"slope", Array{slope, 85}}, {"seed", static_cast<int>(bands.size() + 1)}});
    };
    const char* shape = mountain ? "broken" : "round";
    if (quay) stone("block", -0.15, 0.8, 0.94, 1, 0.96, 1.1, 0.09, "any", 0);
    else {
        stone(shape, -0.55, 0.52, 0.94, mountain ? 1 : meadow ? 0.16 : 0.48, 0.68, 1.15, 0.12, "any", 0);
        stone(shape, -0.34, 0.95, 0.51, meadow ? 0.25 : 0.84, 0.32, 0.57, 0.07, "any", 0);
        stone(shape, -0.25, 0.88, 0.28, meadow ? 0.27 : 0.72, 0.12, 0.3, 0.035, "any", 0);
        stone("broken", 0.12, 1.2, 0.8, 0.85, 0.5, 0.95, 0.1, "outer", 0);
        stone("broken", 0.7, 2.5, 0.86, 1, 0.52, 1.2, 0.14, "any", 36);
        stone("round", 0.48, 1.56, 0.26, 0.74, 0.09, 0.21, 0.025, "inner", 0);
    }
    const double beach = name == "lake-shore" ? 1.65 : meadow ? 0.54 : 1.03;
    stone("round", -0.12, beach, 0.21, meadow ? 0.15 : 0.46, 0.045, 0.115, 0.012, "any", 0);
    bands.emplace_back(Object{{"layer", "Gravel"}, {"distance", Array{-0.4, beach}}, {"density", 1}, {"fade", 0.55}, {"seed", 42}});
    if (!quay) bands.emplace_back(Object{{"plant", "Grass"}, {"distance", Array{beach * 0.68, beach + (meadow ? 2.9 : 1.72)}},
        {"fade", 0.61}, {"density", meadow ? 1.0 : 0.82}, {"slope", Array{0, 36}}, {"scale", Array{0.6, 1.0}}, {"seed", 43}});
    return write(Value(Object{{"version", 1}, {"bands", std::move(bands)}}));
}

bool read_bank(std::string_view text, BankRule& out, std::string& error) {
    Value root;
    ParseError issue;
    if (!parse(text, root, issue) || !root.find("version") || root.find("version")->as_int() != 1 || !root.find("bands") ||
        root.find("bands")->type() != Type::Array || root.find("bands")->as_array().empty() || root.find("bands")->as_array().size() > 64) {
        error = "a bank needs version 1 and 1 to 64 bands"; return false;
    }
    BankRule rule;
    rule.hash = core::fnv1a64(text);
    for (const auto& row : root.find("bands")->as_array()) {
        BankBand b;
        const auto label = "bank band " + std::to_string(rule.bands.size() + 1);
        if (row.type() != Type::Object) { error = label + " needs an object"; return false; }
        for (const auto& [key, value] : row.as_object()) if (!field(b, key, value)) { error = label + " has an invalid " + key; return false; }
        if (b.from == b.to || int(!b.prefabs.empty()) + int(!b.plant.empty()) + int(!b.layer.empty()) != 1) {
            error = label + " needs a width and one of prefabs, plant or layer"; return false;
        }
        rule.bands.push_back(std::move(b));
    }
    out = std::move(rule);
    return true;
}

bool read_bank_edits(std::string_view text, BankEdits& out, std::string& error) {
    out.clear();
    if (text.empty()) return true;
    Value rows;
    ParseError issue;
    const auto fail = [&] { error = "bank edits need unique stable ids and a removal or a complete placement"; return false; };
    if (!parse(text, rows, issue) || rows.type() != Type::Object) return fail();
    for (const auto& [key, v] : rows.as_object()) {
        BankEdit e;
        auto& p = e.piece;
        if (!scene::parse_stable_ref(key, p.id) || out.contains(p.id)) return fail();
        e.removed = v.is_null();
        if (!e.removed) {
            if (v.type() != Type::Array || v.as_array().size() != 11) return fail();
            const auto& a = v.as_array();
            if (!whole(a[0], p.band, 63) || !whole(a[1], p.variant, 511) || !number(a[2], p.scale, 0.001, 100)) return fail();
            std::size_t i = 3;
            for (float* f : {&p.position.x, &p.position.y, &p.position.z, &p.rotation.x, &p.rotation.y, &p.rotation.z, &p.rotation.w})
                if (!number(a[i++], *f, -1e8, 1e8)) return fail();
            e.prefab = a[10].as_string();
            if (!e.prefab.empty() && !model_name(e.prefab)) return fail();
            const auto q = p.rotation;
            if (std::abs(q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w - 1) > 0.001f) return fail();
        }
        out.emplace(p.id, e);
    }
    return true;
}

std::string write_bank_edits(const BankEdits& edits) {
    Object rows;
    for (const auto& [key, e] : edits) {
        const auto& p = e.piece;
        Value v;
        if (!e.removed) v = Array{static_cast<int>(p.band), static_cast<int>(p.variant), double(p.scale), double(p.position.x), double(p.position.y),
            double(p.position.z), double(p.rotation.x), double(p.rotation.y), double(p.rotation.z), double(p.rotation.w), e.prefab};
        rows.emplace_back(scene::stable_ref_text(key), std::move(v));
    }
    return rows.empty() ? std::string() : write_line(Value(std::move(rows)));
}

}  // namespace jage::water
