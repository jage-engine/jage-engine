#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include <string>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/schema/schema.hpp"

// The world placement of a document entity, composed in double precision from its Transform chain (index and packages).
namespace jage::streaming::detail {

// a 3 x 4 affine transform, rows of (rotation-scale | translation)
struct Affine {
    double m[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    [[nodiscard]] Affine operator*(const Affine& b) const noexcept {
        Affine r;
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 4; ++j) {
                double v = m[i * 4 + 0] * b.m[0 * 4 + j] + m[i * 4 + 1] * b.m[1 * 4 + j] + m[i * 4 + 2] * b.m[2 * 4 + j];
                if (j == 3) v += m[i * 4 + 3];
                r.m[i * 4 + j] = v;
            }
        }
        return r;
    }
    void apply(const double* p, double* out) const noexcept {
        for (int i = 0; i < 3; ++i) out[i] = m[i * 4 + 0] * p[0] + m[i * 4 + 1] * p[1] + m[i * 4 + 2] * p[2] + m[i * 4 + 3];
    }
    [[nodiscard]] double max_scale() const noexcept {
        double best = 0;
        for (int j = 0; j < 3; ++j) best = std::max(best, std::sqrt(m[j] * m[j] + m[4 + j] * m[4 + j] + m[8 + j] * m[8 + j]));
        return best;
    }
    [[nodiscard]] double det() const noexcept {
        return m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
    }
};

// Column-major 3x4 (m[col * 3 + row]) into row-major Affine (m[row * 4 + col]).
[[nodiscard]] inline Affine affine_from_column_major(const double col3x4[12]) noexcept {
    Affine a;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) a.m[row * 4 + col] = col3x4[col * 3 + row];
        a.m[row * 4 + 3] = col3x4[9 + row];
    }
    return a;
}

inline bool read_numbers(const core::json::Value* v, double* out, std::size_t n) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != n) return false;
    for (std::size_t i = 0; i < n; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = v->as_array()[i].as_double(); }
    return true;
}

inline Affine local_transform(const core::json::Value& t) {
    double p[3] = {0, 0, 0}, q[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1};
    (void)read_numbers(t.find("position"), p, 3);
    (void)read_numbers(t.find("rotation"), q, 4);
    (void)read_numbers(t.find("scale"), s, 3);
    const double len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (len > 0) for (double& c : q) c /= len; else { q[0] = q[1] = q[2] = 0; q[3] = 1; }
    const double x = q[0], y = q[1], z = q[2], w = q[3];
    const double r[9] = {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w),
                         2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
                         2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)};
    Affine a;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) a.m[i * 4 + j] = r[i * 3 + j] * s[j];
        a.m[i * 4 + 3] = p[i];
    }
    return a;
}

// every EntityRef text of a component value, with its field path
inline void collect_refs(const schema::Type& type, const core::json::Value& object, const std::string& prefix, std::vector<std::pair<std::string, std::string>>& out) {
    for (const schema::Field& f : type.fields) {
        const core::json::Value* v = object.find(std::string(f.name));
        if (v == nullptr) continue;
        const auto one = [&](const core::json::Value& cell, schema::Kind kind, std::uint64_t nested, const std::string& path) {
            if (kind == schema::Kind::EntityRef) { if (cell.type() == core::json::Type::String && !cell.as_string().empty()) out.emplace_back(path, cell.as_string()); }
            else if (kind == schema::Kind::Struct) { if (const schema::Type* n = schema::find_type(nested)) collect_refs(*n, cell, path + ".", out); }
        };
        const std::string path = prefix + std::string(f.name);
        if ((f.kind == schema::Kind::Buffer || f.count > 1) && v->type() == core::json::Type::Array) {
            std::size_t i = 0;
            for (const core::json::Value& e : v->as_array()) one(e, f.kind == schema::Kind::Buffer ? f.element : f.kind, f.type, path + "[" + std::to_string(i++) + "]");
        } else {
            one(*v, f.kind, f.type, path);
        }
    }
}

// every AssetRef id of a component value, nested structs, arrays and buffers included
inline void collect_assets(const schema::Type& type, const core::json::Value& object, std::vector<std::uint64_t>& out) {
    for (const schema::Field& f : type.fields) {
        const core::json::Value* v = object.find(std::string(f.name));
        if (v == nullptr) continue;
        const auto one = [&](const core::json::Value& cell, schema::Kind kind, std::uint64_t nested) {
            if (kind == schema::Kind::AssetRef) {
                if (cell.type() == core::json::Type::String && cell.as_string().size() == 16) {
                    const std::uint64_t id = std::strtoull(cell.as_string().c_str(), nullptr, 16);
                    if (id != 0) out.push_back(id);
                }
            } else if (kind == schema::Kind::Struct) {
                if (const schema::Type* n = schema::find_type(nested)) collect_assets(*n, cell, out);
            }
        };
        if ((f.kind == schema::Kind::Buffer || f.count > 1) && v->type() == core::json::Type::Array) {
            for (const core::json::Value& e : v->as_array()) one(e, f.kind == schema::Kind::Buffer ? f.element : f.kind, f.type);
        } else {
            one(*v, f.kind, f.type);
        }
    }
}

}  // namespace jage::streaming::detail
