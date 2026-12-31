#include "jage/sequencer/player.hpp"

namespace jage::sequencer {
namespace {

bool lanes(const core::json::Value& input, schema::Kind kind, tween::Value& out) {
    using schema::Kind;
    const unsigned size = kind == Kind::Vec2 ? 2 : kind == Kind::Vec3 ? 3 :
        (kind == Kind::Quat || kind == Kind::Color || kind == Kind::Vec4) ? 4 : 1;
    if (size == 1) {
        if (input.type() == core::json::Type::Bool && kind == Kind::Bool) {
            out.v[0] = input.as_bool() ? 1 : 0;
            return true;
        }
        if (!input.is_number()) return false;
        out.v[0] = input.as_double();
        return true;
    }
    const auto& values = input.as_array();
    if (values.size() != size) return false;
    for (unsigned i = 0; i < size; ++i) {
        if (!values[i].is_number()) return false;
        out.v[i] = values[i].as_double();
    }
    return true;
}

}  // namespace

bool read_keys(const core::json::Value& array, schema::Kind kind, tween::KeyTrack& keys) {
    std::vector<tween::TrackKey> source;
    for (const auto& entry : array.as_array()) {
        tween::TrackKey key;
        if (!entry.find("t") || !entry.find("v") || !lanes(*entry.find("v"), kind, key.value)) return false;
        key.time_ns = entry.find("t")->as_int();
        if (const auto* ease = entry.find("ease"); ease && !tween::parse_ease(ease->as_string(), key.ease)) return false;
        if (const auto* step = entry.find("step")) key.step = step->as_bool();
        if (const auto* slope = entry.find("out_slope")) {
            if (!lanes(*slope, kind, key.out_slope)) return false;
            key.hermite = true;
        }
        if (const auto* slope = entry.find("in_slope")) {
            if (!lanes(*slope, kind, key.in_slope)) return false;
            if (!source.empty()) source.back().hermite = true;
        }
        source.push_back(key);
    }
    return keys.assign(kind, source);
}
}  // namespace jage::sequencer
