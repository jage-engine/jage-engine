#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

// The Manifold exception boundary (manifold_boundary.cpp): plain data in and out, every error a value.
namespace jage::csg::detail {

// Position, normal, tangent with handedness, uv0, uv1 and material slot.
inline constexpr std::uint32_t kProps = 15, kNormal = 3, kTangent = 6;

struct Mesh64 {
    std::uint32_t num_prop = 3;  // x, y, z first
    std::vector<double> vert;
    std::vector<std::uint32_t> tri;
    std::vector<std::uint32_t> merge_from, merge_to;
    std::vector<std::uint32_t> face_id;          // per triangle, kept through every operation: JAGE's material slot
    std::vector<std::uint32_t> run_index;        // triangle-vertex offsets of the runs, one more than the runs
    std::vector<std::uint32_t> run_original_id;  // per run
    bool subtraction_faces = false;  // with_cut_faces already reversed this tool's normals and handedness
};

struct Handle;
struct HandleDeleter { void operator()(Handle* h) const noexcept; };
using Owned = std::unique_ptr<Handle, HandleDeleter>;

enum class BoolOp : std::uint8_t { Add, Subtract, Intersect };
struct Box { std::array<double, 3> min{}, max{}; };
using Affine = std::array<double, 12>;  // column-major 3x4: three axis columns, then the translation

// A solid of the mesh under a new original id; `merge` derives the merge vectors for property seams first.
[[nodiscard]] Owned from_mesh(const Mesh64& mesh, bool merge, std::uint32_t& original_id, std::string& error);
[[nodiscard]] Owned empty_solid();
[[nodiscard]] Owned copy(const Handle& h);
[[nodiscard]] Owned boolean(const Handle& a, const Handle& b, BoolOp op, std::string& error);
[[nodiscard]] Owned batch(std::span<const Handle* const> solids, BoolOp op, std::string& error);
[[nodiscard]] Owned hull_of_points(std::span<const double> xyz, std::string& error);
[[nodiscard]] Owned hull_of(const Handle& h, std::string& error);
[[nodiscard]] Owned transform(const Handle& h, const Affine& m, std::string& error);
[[nodiscard]] Owned trim_by_plane(const Handle& h, const std::array<double, 3>& normal, double offset, std::string& error);
[[nodiscard]] bool split_by_plane(const Handle& h, const std::array<double, 3>& normal, double offset, Owned& above, Owned& below, std::string& error);
[[nodiscard]] bool decompose(const Handle& h, std::vector<Owned>& parts, std::string& error);
// Polygons (outer rings counter-clockwise, holes clockwise) in the xz plane after Clipper2's union clean-up, extruded along +y.
[[nodiscard]] Owned extrude(std::span<const std::vector<std::array<double, 2>>> polygons, double height, std::string& error);
[[nodiscard]] bool to_mesh(const Handle& h, Mesh64& out, std::string& error);
// Manifold's 64-bit indices as JAGE's 32-bit ones; false, with `out` empty, when a value does not fit.
[[nodiscard]] bool narrow_indices(std::span<const std::uint64_t> in, std::vector<std::uint32_t>& out);
[[nodiscard]] double volume(const Handle& h);
[[nodiscard]] double surface_area(const Handle& h);
[[nodiscard]] Box bounds(const Handle& h);
[[nodiscard]] bool is_empty(const Handle& h);
[[nodiscard]] std::size_t triangle_count(const Handle& h);
[[nodiscard]] int genus(const Handle& h);
[[nodiscard]] bool status(const Handle& h, std::string& error);
[[nodiscard]] const char* manifold_version() noexcept;
// Runs a throwing call inside the boundary's guard: the caller sees the error text, never an exception.
[[nodiscard]] bool guard_self_test(std::string& error);

}  // namespace jage::csg::detail
