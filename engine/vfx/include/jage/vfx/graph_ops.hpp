#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/weather/gusts.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::vfx {
class WorldCollider;
struct ShapeMesh;
}  // namespace jage::vfx

// The interpreter of a compiled VFX graph program (CPU form): each operation computes what its vg_ function or expression of
// vfx_sim.slang and the GPU form's generator compute (manual chapter 49, "The CPU form").
namespace jage::vfx::graph {

inline constexpr std::uint32_t kLanes = 64;               // particles of one batch: a register holds width x kLanes words
inline constexpr std::uint32_t kCameraFloats = 18;        // MainCamera's outputs in order: position, forward, up, right, fov, near, far, aspect, pixel size
inline constexpr std::uint32_t kRecordFloats = 16;        // ExpandRecord: position and roll, size and colour, velocity and frame, rotation and flags
inline constexpr std::uint32_t kRecordAlive = 4u;         // the record's flag of a drawn particle

// The rows of a world without a Weather: the renderer's default wind, steady
[[nodiscard]] weather::GustRows scene_wind_rows() noexcept;

// What every batch of a step reads: the frame, the property block, the tables and the program's constants.
struct ExecFrame {
    float dt = 0, total_time = 0;
    std::uint32_t effect_seed = 0, system_seed = 0;       // system_seed = hash32(effect_seed, system index); the frame section's is the effect's
    std::array<float, 16> local_to_world{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};  // column major, scene::Mat4's order
    std::array<float, 16> world_to_local{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::array<float, 16> view{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::array<float, kCameraFloats> camera{0, 0, 0, 0, 0, -1, 0, 1, 0, 1, 0, 0, 60, 0.1f, 1000, 1, 1, 1};
    weather::GustRows wind = scene_wind_rows();           // Scene Wind's air, relative to the world's origin
    float wind_exposure = 1;                              // the ground's lee or ridge at the effect
    std::span<const std::uint32_t> properties;            // the property block: slots x 4 words
    const Program* program = nullptr;                     // constants, property slots, frame values, tables
    std::span<const std::uint32_t> asset_handles;         // per program asset: the handle asset_handle gives (0: none)
    std::span<const float> tables;                        // gTables with an entity's curve and gradient overrides; empty: the program's
    std::span<const std::uint32_t> table_offsets;         // gpu_table_offsets of the program, which `tables` follows
    const WorldCollider* world = nullptr;                 // collide's depth shape on the CPU form
    const ShapeMesh* (*mesh)(const void* user, std::uint32_t handle) = nullptr;  // a mesh handle's vertices, null when none
    const void* mesh_user = nullptr;
};

// One batch of lanes of one section: its registers, the particles' inputs and what its effects write.
struct ExecBatch {
    std::uint32_t count = 0;                              // lanes in use, at most kLanes
    std::uint32_t* uniform = nullptr;                     // registers the same in every lane (offsets of ExecSection)
    std::uint32_t* lanes = nullptr;                       // the batch's own registers
    std::array<std::uint32_t, kLanes> serial{}, seed{}, spawn_index{}, strip{}, strip_index{};
    std::array<float, kLanes> spawn_count{}, spawn_time{};
    std::array<std::uint8_t, kLanes> active{}, alive{}, visible{};  // active: the lanes the section runs for
    // stored attributes: component c of layout attribute a at state[component_base[a] + c][slot]; lane l is slot first_slot + l
    std::uint32_t* const* state = nullptr;
    std::span<const std::uint32_t> component_base;
    std::uint32_t first_slot = 0;
    // source attributes: lane l reads words source[source_record[l] * source_words + source_offset[i] + c]
    std::span<const std::uint32_t> source;
    std::array<std::uint32_t, kLanes> source_record{};
    std::span<const std::uint32_t> source_offset;
    std::uint32_t source_words = 0;
    // trigger_event: per lane and event, the events (count) and their source words, appended in lane order
    struct Event { std::uint32_t event = 0, lane = 0, count = 0, first_word = 0; };
    std::vector<Event>* events = nullptr;
    std::vector<std::uint32_t>* event_words = nullptr;
    // write_record: lane l's record into records[l * kRecordFloats], with its visibility in visible
    float* records = nullptr;
    bool axes = false;                                    // the output's alignment is "axes": the record's rotation comes from axisX, axisY, axisZ
    bool world_space = false;                             // the system's space: positions are world positions
    bool initialize = false;                              // the Initialize section: particle_total_time counts from the spawn
};

// Where each register of a section lives: in the uniform block (computed once a step) or in a batch's lanes.
struct ExecSection {
    const Section* section = nullptr;
    std::vector<std::uint32_t> offset;                    // word offset of register r in its block
    std::vector<std::uint8_t> uniform;                    // 1: register r is in the uniform block
    std::uint32_t uniform_words = 0, lane_words = 0;
    std::vector<std::uint32_t> uniform_ops, lane_ops;     // the ops of each kind, in program order
};
// Places a section's registers; an op is uniform when it reads no particle value (manual 49, "The CPU form").
[[nodiscard]] ExecSection plan_section(const Section& s);
// Runs op i of a section for the batch's lanes (all kLanes lanes for a uniform op).
void execute(const ExecFrame& f, const ExecSection& s, std::uint32_t i, ExecBatch& b);
// Runs the uniform ops into b.uniform (kLanes copies each), then the lane ops.
void run_uniform(const ExecFrame& f, const ExecSection& s, ExecBatch& b);
void run_lanes(const ExecFrame& f, const ExecSection& s, ExecBatch& b);

// The record write_record makes, as csSimulate writes the module path's: a pure function of its 13 inputs (manual 49).
struct RecordInputs {
    std::array<float, 3> position{}, color{1, 1, 1}, scale{1, 1, 1}, angle{}, velocity{}, pivot{}, axis_x{1, 0, 0}, axis_y{0, 1, 0}, axis_z{0, 0, 1};
    float alpha = 1, size = 0.1f, tex_index = 0;
    bool visible = true, world = false, axes = false;
};
[[nodiscard]] std::array<float, kRecordFloats> record_of(const RecordInputs& in, const std::array<float, 16>& local_to_world) noexcept;
// The record's last word: a pivot offset (the negated pivot, in sizes), x and y in 11 bits of 1/256, z in 10 bits of 1/128 (vfx_sim.slang's pack_pivot).
[[nodiscard]] std::uint32_t pack_pivot(const std::array<float, 3>& offset) noexcept;
[[nodiscard]] std::array<float, 3> unpack_pivot(std::uint32_t word) noexcept;

// The inverse trigonometric functions both forms share (vg_asin, vg_acos, vg_atan, vg_atan2 of vfx_sim.slang; manual 49).
[[nodiscard]] float asin_rule(float x) noexcept;
[[nodiscard]] float acos_rule(float x) noexcept;
[[nodiscard]] float atan_rule(float x) noexcept;
[[nodiscard]] float atan2_rule(float y, float x) noexcept;

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
