#include "world_audit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <set>

#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/profiler.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/scene/transform.hpp"
#include "jage/spline/spline.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/water/lake.hpp"
#include "jage/water/water.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using schema::Vec3;
namespace nav = navigation;

struct Line { Vec3 from, to; };
struct Rules {
    std::vector<Line> lines;
    std::vector<Vec3> water;
    std::optional<float> level;
    std::uint32_t profile = 0;
    float gloss = 0.98f;
};

bool scalar(const Value& v) { return v.is_number() && std::abs(v.as_double()) <= 1e9; }
bool vector(const Value& v, Vec3& out) {
    if (v.type() != Type::Array || v.as_array().size() != 3) return false;
    const auto& a = v.as_array();
    if (!std::all_of(a.begin(), a.end(), scalar)) return false;
    out = {static_cast<float>(a[0].as_double()), static_cast<float>(a[1].as_double()), static_cast<float>(a[2].as_double())};
    return true;
}

bool read_rules(const scene::Project& project, const std::string& name, Rules& rules, std::string& error) {
    std::string path;
    if (!project.scene_path(name, "world-audit.json", path, error)) return false;
    if (!platform::exists(path)) return true;
    std::vector<std::uint8_t> bytes;
    Value v;
    core::json::ParseError why;
    if (!platform::read_file_bounded(path, 4 * 1024 * 1024, bytes) || bytes.empty() ||
        !core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), v, why) || v.type() != Type::Object) {
        error = "world-audit.json must contain a JSON object of at most 4 MiB";
        return false;
    }
    for (const auto& [key, val] : v.as_object()) {
        error = "world-audit.json: invalid " + key;
        if (key == "walk_lines" && val.type() == Type::Array) {
            for (const auto& pair : val.as_array()) {
                Line l;
                if (pair.type() != Type::Array || pair.as_array().size() != 2 || !vector(pair.as_array()[0], l.from) || !vector(pair.as_array()[1], l.to)) return false;
                rules.lines.push_back(l);
            }
        } else if (key == "water_points" && val.type() == Type::Array) {
            for (const auto& p : val.as_array()) if (!vector(p, rules.water.emplace_back())) return false;
        } else if (key == "water_level" && scalar(val) && project.document(name)->kind == "world") rules.level = static_cast<float>(val.as_double());
        else if (key == "profile" && val.type() == Type::Int && val.as_uint() < nav::kMaxProfiles) rules.profile = static_cast<std::uint32_t>(val.as_uint());
        else if (key == "max_smoothness" && scalar(val) && val.as_double() >= 0 && val.as_double() <= 1) rules.gloss = static_cast<float>(val.as_double());
        else return false;
    }
    error.clear();
    return true;
}

template<class T>
bool read(const scene::Entity& e, const char* name, T& out) {
    const auto it = e.components.find(name);
    if (it == e.components.end()) return false;
    const auto* type = schema::find_type(name);
    std::vector<schema::Issue> issues;
    return type && schema::from_json(*type, it->second, &out, issues, scene::scene_ref_codec());
}

bool enabled(const scene::Document& doc, const scene::Entity& e) {
    for (auto* p = &e; p; p = doc.find(p->parent)) {
        const auto it = p->components.find("Enabled");
        const auto* v = it == p->components.end() ? nullptr : it->second.find("value");
        if (v && v->type() == Type::Bool && !v->as_bool()) return false;
    }
    return true;
}

Vec3 minus(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
bool finite(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
bool invertible(const scene::Mat4& m) {
    const auto* a = m.m;
    const auto cross = scene::cross({a[0], a[1], a[2]}, {a[4], a[5], a[6]});
    const float d = scene::dot(cross, {a[8], a[9], a[10]});
    return std::isfinite(d) && d != 0;
}

struct MeshCheck { std::string missing, topology; };
std::string topology(const assets::MeshPrimitive& part) {
    if (part.indices.empty() || part.indices.size() % 3 != 0) return "empty or incomplete triangle list";
    using Face = std::array<std::uint32_t, 3>;
    struct Edge { unsigned count = 0; bool ascending = false; };
    std::map<std::pair<std::uint32_t, std::uint32_t>, Edge> edges;
    std::set<Face> faces;
    std::map<std::array<float, 3>, std::uint32_t> welded;
    for (std::size_t k = 0; k < part.indices.size(); k += 3) {
        Vec3 p[3];
        Face face{};
        for (std::size_t c = 0; c < 3; ++c) {
            const auto idx = part.indices[k + c];
            if (idx >= part.positions.size()) return "index outside vertex buffer";
            const auto& v = part.positions[idx];
            p[c] = {v.x, v.y, v.z};
            if (!finite(p[c])) return "non-finite vertex";
            face[c] = welded.emplace(std::array{v.x, v.y, v.z}, idx).first->second;
        }
        const Vec3 n = scene::cross(minus(p[1], p[0]), minus(p[2], p[0]));
        if (!finite(n) || (n.x == 0 && n.y == 0 && n.z == 0)) return "degenerate triangle";
        auto key = face;
        std::sort(key.begin(), key.end());
        if (!faces.insert(key).second) return "duplicate triangle";
        for (std::size_t c = 0; c < 3; ++c) {
            const auto a = face[c], b = face[(c + 1) % 3];
            auto& edge = edges[std::minmax(a, b)];
            if (++edge.count > 2) return "non-manifold edge";
            if (edge.count == 2 && edge.ascending == (a < b)) return "inconsistent winding";
            edge.ascending = a < b;
        }
    }
    return {};
}

struct MaterialCheck { std::string missing, gloss; };
struct Triangle {
    Vec3 a, b, c;
    bool covers(Vec3 p) const {
        const auto area = [](Vec3 u, Vec3 v, Vec3 w) {
            return (static_cast<double>(v.x) - static_cast<double>(u.x)) * (static_cast<double>(w.z) - static_cast<double>(u.z)) -
                   (static_cast<double>(v.z) - static_cast<double>(u.z)) * (static_cast<double>(w.x) - static_cast<double>(u.x));
        };
        const double total = area(a, b, c);
        if (total == 0) return false;
        const double u = area(p, b, c) / total, v = area(a, p, c) / total, w = 1 - u - v;
        return u >= -1e-7 && v >= -1e-7 && w >= -1e-7 && u * static_cast<double>(a.y) + v * static_cast<double>(b.y) + w * static_cast<double>(c.y) >= static_cast<double>(p.y) - 0.01;
    }
};

struct Audit {
    const scene::Project& project;
    WorldAudit& report;
    Rules rules;
    assets::Database db;
    scene::PrefabCache prefabs;
    scene::WorldGrid grid;
    bool streamed = false;
    std::set<std::pair<std::uint32_t, std::uint32_t>> occupied;
    std::map<std::uint64_t, MeshCheck> meshes;
    std::map<std::uint64_t, MaterialCheck> materials;
    std::vector<Triangle> surfaces;
    std::optional<float> ocean;
    struct Shore {
        struct Sample { Vec3 point; bool found = false; };
        std::string scene, id;
        std::vector<Sample> samples;
        bool above = false, below = false;
    };
    std::vector<Shore> shores;
    std::vector<std::string> terrain;

    Audit(const scene::Project& p, WorldAudit& r) : project(p), report(r), db(p.resolved_root()) {}

    const MeshCheck& mesh(std::uint64_t id) {
        auto [it, fresh] = meshes.try_emplace(id);
        auto& m = it->second;
        if (!fresh) return m;
        std::vector<assets::MeshPrimitive> parts;
        core::Sha256 hash;
        std::string why;
        if (!id || !assets::load_model_primitives(db, assets::AssetId{id}, parts, hash, why) || parts.empty()) {
            m.missing = id ? "mesh " + assets::AssetId{id}.str() + " cannot be loaded: " + why : "no mesh assigned";
        } else {
            for (const auto& part : parts) {
                m.topology = topology(part);
                if (!m.topology.empty()) break;
            }
        }
        return m;
    }

    const MaterialCheck& material(std::uint64_t id) {
        auto [it, fresh] = materials.try_emplace(id);
        auto& check = it->second;
        if (!fresh) return check;
        renderer::MaterialAsset asset;
        std::vector<std::shared_ptr<const assets::Model>> held;
        std::string text, reason;
        if (!renderer::read_bake_material(db, id, asset, text, held, nullptr, reason)) {
            Value doc;
            core::json::ParseError err;
            if (core::json::parse(text, doc, err) && doc.find("shader") && doc.find("shader")->as_string() == "ShaderGraph") return check;
            check.missing = reason;
            return check;
        }
        for (const auto& [slot, ref] : asset.textures) {
            if (ref.empty()) continue;
            const auto paths = renderer::bake_reference_sources(db, ref);
            if (paths.empty() || !std::all_of(paths.begin(), paths.end(), [&](const std::string& path) { return platform::is_regular_file(db.checked_file(path)); })) {
                check.missing = "missing texture " + ref + " in " + slot;
                break;
            }
        }
        const auto& s = asset.surface;
        if ((asset.shader == "Lit" || asset.shader == "ComplexLit" || asset.shader == "SimpleLit") && s.specular_highlights) {
            if (s.smoothness > rules.gloss || s.smoothness < 0) check.gloss = "smoothness " + std::to_string(s.smoothness);
            if (s.workflow == renderer::WorkflowMode::Specular || asset.shader == "SimpleLit") {
                const auto& c = s.spec_color;
                if (std::max({c.r, c.g, c.b}) > 1 || std::min({c.r, c.g, c.b}) < 0) check.gloss = "specular colour outside [0,1]";
            }
        }
        return check;
    }

    std::string collision(const scene::Entity& e, bool valid) {
        physics::Collider c;
        if (!valid || !read(e, "Collider", c)) return "invalid collider or transform";
        if (!c.collides_with) return "collider mask blocks no layer";
        using Kind = physics::ShapeKind;
        if (c.shape == Kind::Mesh || c.shape == Kind::Convex) {
            const auto& m = mesh(c.mesh.id);
            if (!m.missing.empty()) return "collider " + m.missing;
            if (c.shape == Kind::Mesh && !m.topology.empty()) return "collider " + m.topology;
        } else if (c.shape == Kind::Csg) {
            if (!e.components.contains("CsgBody")) return "no CSG body for collider";
        } else if (c.shape == Kind::Heightfield) return "heightfield has no saved shape data";
        else if (!(c.size.x > 0) || (c.shape != Kind::Sphere && !(c.size.y > 0)) || (c.shape == Kind::Box && !(c.size.z > 0))) return "non-positive collider extent";
        return {};
    }

    void water(const scene::Entity& e, const scene::Mat4& m, const std::string& name, Vec3 at) {
        auto flag = [&](std::string why) { report.findings.push_back({"water_plane", name, e.id.str(), std::move(why), at}); };
        if (e.components.contains("Ocean")) {
            if (ocean) flag("multiple oceans in one world");
            else ocean = at.y;
        }
        if (!e.components.contains("Water")) return;
        water::Water w;
        if (!read(e, "Water", w) || !invertible(m)) { flag("invalid water or transform"); return; }
        if (w.kind == water::WaterKind::Lake) {
            const float x = w.size.x / 2, y = w.size.y / 2, z = w.size.z / 2;
            if (!(x > 0 && y > 0 && z > 0)) { flag("non-positive lake extent"); return; }
            const auto a = m.transform_point({-x, y, -z}), b = m.transform_point({-x, y, z});
            const auto c = m.transform_point({x, y, z}), d = m.transform_point({x, y, -z});
            if (!finite(a) || !finite(b) || !finite(c) || !finite(d) || m.m[5] <= 0 ||
                std::max({a.y, b.y, c.y, d.y}) - std::min({a.y, b.y, c.y, d.y}) > 0.01f) {
                flag("lake surface is tilted or inverted");
                return;
            }
            if (e.components.contains("LakeOutline")) {
                water::LakeOutline outline;
                if (!read(e, "LakeOutline", outline)) { flag("invalid lake outline"); return; }
                const auto shape = water::lake_shape(outline, {std::hypot(m.m[0], m.m[2]), std::hypot(m.m[8], m.m[10])});
                if (!shape.error.empty()) { flag(shape.error); return; }
                const auto top = [&](schema::Vec2 p) { return m.transform_point({p.x, y, p.y}); };
                const auto points = shape.triangles();
                for (std::size_t i = 0; i + 2 < points.size(); i += 3)
                    surfaces.push_back({top(points[i]), top(points[i + 1]), top(points[i + 2])});
                auto& shore = shores.emplace_back(Shore{name, e.id.str(), {}});
                for (const auto& edge : shape.edges) {
                    const auto from = top(edge.a), to = top(edge.b);
                    const int steps = static_cast<int>(std::clamp(std::ceil(std::hypot(to.x - from.x, to.z - from.z)), 1.0f, 4096.0f));
                    for (int i = 0; i < steps; ++i) {
                        const float t = float(i) / float(steps);
                        shore.samples.push_back({{std::lerp(from.x, to.x, t), from.y, std::lerp(from.z, to.z, t)}});
                    }
                }
                return;
            }
            surfaces.push_back({a, b, c});
            surfaces.push_back({a, c, d});
        } else {
            spline::Spline curve;
            spline::SplineSweep sweep;
            if (!read(e, "Spline", curve) || !read(e, "SplineSweep", sweep) || w.depth <= 0) { flag("river needs a spline, sweep and positive depth"); return; }
            const auto ribbon = spline::sweep_mesh(spline::Curve::from(curve), spline::sweep_params(sweep));
            if (ribbon.indices.empty()) flag("empty river ribbon");
            for (std::size_t i = 0; i + 2 < ribbon.indices.size(); i += 3) {
                const auto point = [&](std::size_t k) { return m.transform_point(ribbon.positions[ribbon.indices[i + k]]); };
                surfaces.push_back({point(0), point(1), point(2)});
            }
        }
    }

    void placement(const scene::Document& doc, const scene::Entity& e, const std::string& name, const std::string& cell) {
        if (!enabled(doc, e)) return;
        const auto m = scene::document_world_matrix(doc, e.id);
        const Vec3 at = m.transform_point({});
        const auto flag = [&](std::string check, std::string why) {
            report.findings.push_back({std::move(check), name, e.id.str(), std::move(why), finite(at) ? at : Vec3{}});
        };
        const bool valid = finite(at) && invertible(m);
        const bool drawn = e.components.contains("MeshRenderer");
        const bool placed = drawn || e.components.contains("Water") || e.components.contains("Collider") || e.components.contains("SpriteRenderer");
        if (placed && !valid) flag("misplaced", "singular or non-finite world transform");
        if (!finite(at)) return;
        if (streamed && placed) {
            const auto key = streaming::grid_lookup(grid).cell_of(static_cast<double>(at.x), static_cast<double>(at.z));
            std::string expected;
            if (key != streaming::kNoChunk) {
                const auto ix = key % grid.count_x, iz = key / grid.count_x;
                occupied.emplace(ix, iz);
                expected = grid.key_of(ix, iz);
            }
            if (!cell.empty() && !e.parent.valid() && expected != cell)
                flag("misplaced", expected.empty() ? "root outside the world grid" : "root belongs in " + expected);
        }
        if (e.components.contains("Collider")) {
            const auto fault = collision(e, valid);
            if (!fault.empty()) flag("collision", fault);
        }
        water(e, m, name, at);
        if (e.components.contains("SpriteRenderer")) {
            renderer::SpriteRenderer sprite;
            assets::SpriteInfo info;
            if (!read(e, "SpriteRenderer", sprite) || !assets::read_sprite(db, assets::AssetId{sprite.sprite.id}, info)) flag("missing", "missing sprite");
            if (sprite.material.id) {
                const auto& paint = material(sprite.material.id);
                if (!paint.missing.empty()) flag("missing", paint.missing);
            }
        }
        if (!drawn) return;
        if (!e.components.contains("Water") && !e.components.contains("Ocean")) {
            const auto* owner = &e;
            while (owner && !owner->components.contains("Collider")) owner = doc.find(owner->parent);
            if (!owner) flag("collision", "rendered mesh has no collider");
            else {
                physics::Collider c;
                if (read(*owner, "Collider", c) && c.trigger) flag("collision", "trigger does not block movement");
            }
        }
        renderer::MeshRenderer mr;
        if (!read(e, "MeshRenderer", mr)) { flag("missing", "invalid mesh or material reference"); return; }
        const auto& model = mesh(mr.mesh.id);
        if (!model.missing.empty()) flag("missing", model.missing);
        if (!model.topology.empty()) flag("topology", model.topology + " in mesh " + assets::AssetId{mr.mesh.id}.str());
        for (std::size_t k = 0; k < renderer::material_count(mr); ++k) {
            const auto id = renderer::material_of(mr, k);
            if (!id) continue;
            const auto& paint = material(id);
            if (!paint.missing.empty()) flag("missing", paint.missing);
            if (!paint.gloss.empty()) flag("specular", paint.gloss + " in material " + assets::AssetId{id}.str());
        }
    }

    bool inspect(const std::string& name, const std::string& cell, scene::Document& expanded, std::string& error) {
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (!project.load_document(name, doc, issues, error)) return false;
        if (name == report.name) grid = doc.grid();
        const auto loader = scene::project_prefab_loader(project, prefabs);
        (void)scene::expand_prefabs(doc, loader, expanded, issues, prefabs);
        std::map<std::string, std::vector<scene::LocalId>> by_name;
        if (!issues.empty()) for (auto id : doc.all()) by_name[doc.find(id)->name].push_back(id);
        std::map<std::pair<std::string, std::string>, std::size_t> next;
        for (const auto& issue : issues) {
            const bool prefab = issue.field == "prefab";
            scene::LocalId id;
            const auto& ids = by_name[issue.entity];
            auto& index = next[{issue.entity, issue.expected}];
            if (prefab) {
                while (index < ids.size()) {
                    const auto* instance = doc.find(ids[index++]);
                    if (instance->prefab && instance->prefab->path == issue.expected) { id = instance->id; break; }
                }
            } else if (!ids.empty()) id = ids.front();
            const auto at = id.valid() ? scene::document_world_matrix(doc, id).transform_point({}) : Vec3{};
            const auto* check = prefab ? "missing" : issue.component == "Collider" ? "collision" : "document";
            report.findings.push_back({check, name, id.valid() ? id.str() : issue.entity, issue.message, finite(at) ? at : Vec3{}});
        }
        for (auto id : expanded.all()) placement(expanded, *expanded.find(id), name, cell);
        return true;
    }

    bool chunks(std::string& error) {
        if (static_cast<std::uint64_t>(grid.count_x) * grid.count_z > 1'000'000) {
            error = "world audit supports up to one million grid cells";
            return false;
        }
        std::string folder;
        if (!project.scene_path(report.name, "chunks", folder, error)) return false;
        std::vector<platform::FileInfo> files;
        if (platform::exists(folder) && !platform::list_directory(folder, files)) { error = "cannot list chunks of " + report.name; return false; }
        for (const auto& file : files) {
            if (!file.directory || file.name.starts_with('.')) continue;
            const std::string name = report.name + "/" + file.name;
            std::string path;
            if (!project.scene_path(name, "chunk.json", path, error)) return false;
            if (!platform::exists(path)) continue;
            const auto base = file.name.substr(0, file.name.find('@'));
            std::uint32_t x = 0, z = 0;
            const bool cell = grid.parse_key(base, x, z);
            scene::Document expanded;
            if (!inspect(name, cell ? base : "", expanded, error)) return false;
            if (cell && base == file.name) terrain.push_back(name);
        }
        for (std::uint32_t z = 0; z < grid.count_z; ++z) {
            for (std::uint32_t x = 0; x < grid.count_x; ++x) {
                if (occupied.contains({x, z})) continue;
                Vec3 at{static_cast<float>(grid.origin_x + grid.cell * (x + 0.5)), 0, static_cast<float>(grid.origin_z + grid.cell * (z + 0.5))};
                report.findings.push_back({"empty", report.name + "/" + grid.key_of(x, z), {}, "no active placements in cell", at});
            }
        }
        return true;
    }

    bool coverage(const std::string& name, std::string& error) {
        std::string path;
        if (!project.scene_path(name, scene::kTerrainFile, path, error)) return false;
        if (!platform::exists(path)) return true;
        scene::HeightsHead head;
        std::vector<std::uint8_t> bytes, cut;
        if (!platform::read_file(path, bytes)) { error = "cannot read heights in " + name; return false; }
        if (!scene::check_heights(bytes, head, error)) return false;
        const auto n = head.samples - 1;
        if (!project.scene_path(name, scene::kHolesFile, path, error)) return false;
        if (platform::exists(path)) {
            std::vector<std::uint8_t> holes;
            std::uint32_t count = 0;
            if (!platform::read_file(path, holes)) { error = "cannot read holes in " + name; return false; }
            if (!scene::check_holes(holes, n, cut, count, error)) return false;
        }
        const double spacing = static_cast<double>(head.spacing);
        const auto height = [&](std::size_t i) {
            float h;
            std::memcpy(&h, bytes.data() + sizeof(head) + i * sizeof(h), sizeof(h));
            return static_cast<double>(h);
        };
        const auto x0 = head.corner[0], z0 = head.corner[2], side = static_cast<double>(n) * spacing;
        for (auto& shore : shores) {
            for (auto& sample : shore.samples) {
                const auto p = sample.point;
                const double u = (double(p.x) - x0) / spacing, v = (double(p.z) - z0) / spacing;
                if (sample.found || !(u >= 0 && v >= 0 && u <= n && v <= n)) continue;
                const auto x = std::min(static_cast<std::uint32_t>(u), n - 1), z = std::min(static_cast<std::uint32_t>(v), n - 1);
                if (!cut.empty() && cut[z * n + x]) continue;
                sample.found = true;
                const auto i = z * head.samples + x;
                const double dx = u - x, dz = v - z;
                const double h = dx + dz <= 1 ? height(i) * (1 - dx - dz) + height(i + 1) * dx + height(i + head.samples) * dz :
                    height(i + head.samples + 1) * (dx + dz - 1) + height(i + 1) * (1 - dz) + height(i + head.samples) * (1 - dx);
                const double gap = double(p.y) - (head.corner[1] + h);
                if (gap > 0.1 && !shore.above) {
                    report.findings.push_back({"water_plane", shore.scene, shore.id, "lake edge hangs above terrain by " + std::to_string(gap) + " m", p});
                    shore.above = true;
                } else if (gap < -0.1 && !shore.below) {
                    report.findings.push_back({"water_plane", shore.scene, shore.id, "lake edge buried under terrain by " + std::to_string(-gap) + " m", p});
                    shore.below = true;
                }
            }
        }
        if (!rules.level) return true;
        const double level = static_cast<double>(*rules.level);
        std::vector<const Triangle*> nearby;
        for (const auto& t : surfaces) {
            if (static_cast<double>(std::max({t.a.x, t.b.x, t.c.x})) < x0 || static_cast<double>(std::min({t.a.x, t.b.x, t.c.x})) > x0 + side ||
                static_cast<double>(std::max({t.a.z, t.b.z, t.c.z})) < z0 || static_cast<double>(std::min({t.a.z, t.b.z, t.c.z})) > z0 + side) continue;
            nearby.push_back(&t);
        }
        std::size_t dry = 0;
        Vec3 first{};
        for (std::size_t z = 0; z < n; ++z) for (std::size_t x = 0; x < n; ++x) {
            if (!cut.empty() && cut[z * n + x]) continue;
            const auto i = z * head.samples + x;
            const double ground = head.corner[1] + (height(i + 1) + height(i + head.samples)) * 0.5;
            if (ground >= level) continue;
            ++report.samples;
            if (ocean && static_cast<double>(*ocean) >= level - 0.01) continue;
            const Vec3 point{static_cast<float>(x0 + (static_cast<double>(x) + 0.5) * spacing), static_cast<float>(level),
                             static_cast<float>(z0 + (static_cast<double>(z) + 0.5) * spacing)};
            if (std::none_of(nearby.begin(), nearby.end(), [&](const Triangle* t) { return t->covers(point); })) {
                if (dry == 0) first = point;
                ++dry;
            }
        }
        if (dry) report.findings.push_back({"water_coverage", name, {}, std::to_string(dry) + " submerged terrain quads without water", first});
        return true;
    }

    bool walks(const scene::Document& root, std::string& error) {
        report.lines = rules.lines.size();
        if (rules.lines.empty()) return true;
        nav::TileSet set;
        if (!audit_navigation(project, report.name, root, set, error)) return false;
        if (rules.profile >= set.profiles.size()) { error = "world-audit.json: missing navigation profile"; return false; }
        const auto& tiles = set.profiles[rules.profile].tiles;
        const auto settings = nav::settings_of(set);
        auto m = nav::Mesh::create(settings, rules.profile, std::max(1u, static_cast<std::uint32_t>(tiles.size())), error);
        if (!m) return false;
        for (const auto& t : tiles) if (!m->add_tile_copy(t.mesh_data, error)) return false;
        nav::NavQuery query;
        query.profile = rules.profile;
        const auto profile = nav::profile_of(settings, rules.profile);
        query.extents = {0.05f, profile.snap.y, 0.05f};
        for (std::size_t i = 0; i < rules.lines.size(); ++i) {
            const auto& l = rules.lines[i];
            nav::RayResult ray;
            nav::NavHit end;
            const auto flag = [&](std::string why, Vec3 point) {
                report.findings.push_back({"walk", report.name, {}, "line " + std::to_string(i + 1) + ": " + why, point});
            };
            if (!m->raycast(l.from, l.to, query, ray)) flag("start off navigation mesh", l.from);
            else if (ray.hit) flag("blocked", ray.point);
            else if (!m->sample(l.to, query, end) || std::abs(ray.point.y - end.point.y) > profile.climb + profile.cell_height) flag("end off reachable floor", l.to);
        }
        return true;
    }
};
}  // namespace

core::json::Value AuditFinding::point() const {
    return Value(Array{Value(static_cast<double>(position.x)), Value(static_cast<double>(position.y)), Value(static_cast<double>(position.z))});
}

std::string AuditFinding::text() const {
    char xyz[96];
    std::snprintf(xyz, sizeof xyz, "(%.9g, %.9g, %.9g)", static_cast<double>(position.x), static_cast<double>(position.y), static_cast<double>(position.z));
    return check + " " + xyz + " " + document + (entity.empty() ? "" : "/" + entity) + " " + message;
}

core::json::Value WorldAudit::json() const {
    Array rows;
    rows.reserve(findings.size());
    for (const auto& f : findings) {
        rows.emplace_back(Object{{"check", Value(f.check)}, {"document", Value(f.document)}, {"entity", Value(f.entity)}, {"message", Value(f.message)},
                                 {"position", f.point()}});
    }
    return Value(Object{{"world", Value(name)}, {"walk_lines", Value(static_cast<std::int64_t>(lines))}, {"water_samples", Value(static_cast<std::int64_t>(samples))},
                        {"findings", Value(std::move(rows))}});
}

bool audit_world(const scene::Project& project, const std::string& name, WorldAudit& report, std::string& error) {
    JAGE_PROFILE_ZONE("editor.world.audit", "editor");
    const auto* entry = project.document(name);
    if (!entry || (entry->kind != "scene" && entry->kind != "world")) { error = "expected a saved scene or world: " + name; return false; }
    report = {};
    report.name = name;
    Audit audit(project, report);
    const assets::KeepModels keep;
    audit.streamed = entry->kind == "world";
    if (!read_rules(project, name, audit.rules, error)) return false;
    audit.db.set_listing(assets::Listing::Refuse);
    if (!audit.db.open()) { error = "cannot open project assets: " + audit.db.package_refusal(); return false; }
    scene::Document expanded;
    if (!audit.inspect(name, "", expanded, error)) return false;
    if (audit.streamed && !audit.chunks(error)) return false;
    for (const Vec3 p : audit.rules.water) {
        ++report.samples;
        if (audit.ocean && *audit.ocean >= p.y - 0.01f) continue;
        if (std::none_of(audit.surfaces.begin(), audit.surfaces.end(), [&](const Triangle& t) { return t.covers(p); }))
            report.findings.push_back({"water_coverage", name, {}, "no water at the required height", p});
    }
    if (!audit.shores.empty()) audit.terrain.push_back(name);
    if (audit.rules.level || !audit.shores.empty())
        for (const auto& chunk : audit.terrain) if (!audit.coverage(chunk, error)) return false;
    for (const auto& shore : audit.shores) {
        for (const auto& sample : shore.samples) if (!sample.found) {
            report.findings.push_back({"water_plane", shore.scene, shore.id, "lake edge has no terrain underneath", sample.point});
            break;
        }
    }
    return audit.walks(expanded, error);
}
}  // namespace jage::editor
