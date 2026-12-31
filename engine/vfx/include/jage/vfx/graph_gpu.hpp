#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "jage/vfx/graph.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The VFX graph's GPU form (manual chapter 49, "The GPU form"): one generated Slang compute program per system.
namespace jage::vfx::graph {

// Part of every generated text, so a change of the generator changes every program's hash.
inline constexpr std::uint32_t kGpuFormVersion = 7;
// What a system's state and records may take, so every index stays a 32-bit one, and the outputs a system expands.
inline constexpr std::uint64_t kMaxGpuVectors = 1ull << 28;
inline constexpr std::uint32_t kMaxGpuOutputs = 63;
inline constexpr std::uint32_t kGraphFrameVectors = 27;  // GraphFrame of vfx_sim.slang in float4

// A system's generated program: the text, what it binds and how its buffers are laid out.
struct GpuProgram {
    std::uint32_t system = 0;
    std::string source;            // the Slang text, `import vfx_sim;` and the entries csSimulate and csSimulateLive
    std::uint64_t hash = 0;        // of the text: the file vfx/vg_<hash>.slang of the shader cache
    std::uint32_t capacity = 0, rows = 0, outputs = 0;  // rows: the layout's and the alive flag's
    std::uint32_t alive_row = 0, alive_lane = 0;        // the alive flag: the first free lane of the layout, or a row of its own
    std::uint32_t strips = 0;
    std::vector<std::uint8_t> ribbons;  // 0 quad, 1 stretch, 2 repeat
    std::uint32_t property_slots = 0;
    std::vector<std::uint32_t> texture_words;  // property words that the whole dispatch reads from instance zero
    std::uint32_t source_rows = 0;  // float4 rows of one spawn event's source attributes
    std::uint32_t table_floats = 0;  // gTables of the program: every table of the effect in order
    std::vector<float> tables;      // those tables as the document samples them, which a frame without overrides uploads
    struct Trigger { std::uint32_t base, stride; };
    std::vector<Trigger> triggers;
    std::uint32_t event_base = 0, event_slots = 0, event_vectors = 0;
    bool depth = false;             // reads the last frame's depth (collide, scene depth, position on the depth)
    bool color = false;             // reads the last frame's opaque colour; its records' colour is times GraphFrame::time.w
    bool samples = false;           // imports vfx_graph_sample.slang: binds gSamples and gColor
    std::vector<std::string> buffers;  // the parameter buffers it binds
    std::vector<std::string> alignments;  // per output: an expansion alignment, or "axes"
    std::vector<Issue> issues;      // errors by node: an operation without a GPU form, too many buffers
    bool ok = false;
    // the float4 index of output `o`'s records in the system's range: capacity records of 4 float4, then a live word a slot
    [[nodiscard]] std::uint32_t output_base(std::uint32_t o) const noexcept { return o * (capacity * 4u + (capacity + 3u) / 4u); }
    [[nodiscard]] std::uint32_t record_vectors() const noexcept { return output_base(outputs); }
    [[nodiscard]] std::uint32_t state_vectors() const noexcept { return capacity * rows + (event_slots ? capacity + strips + 1u : 0u); }
};

// Whether an operation has a Slang text; the others are refused at their node.
[[nodiscard]] bool has_gpu_form(Opcode op) noexcept;
// Generates system `system` of a compiled program; `g` gives the attributes' types (the document the program came from).
[[nodiscard]] bool generate_gpu(const Graph& g, const Program& p, std::uint32_t system, GpuProgram& out);
// gTables of a program: every table's samples in table order (a curve 32 floats, a gradient 32 RGBA).
[[nodiscard]] std::vector<float> gpu_tables(const Program& p);
[[nodiscard]] std::vector<std::uint32_t> gpu_table_offsets(const Program& p);

// The CPU spawn events of one frame as the GPU form reads their source attributes (gSource): spawns [first, first + count) read `values`.
struct SourceEvent {
    std::uint32_t first = 0, count = 0;
    std::vector<float> values;  // per source attribute of the system one float4 row, in SystemProgram::source_attributes order
};
[[nodiscard]] std::vector<float> gpu_sources(const GpuProgram& gp, const std::vector<SourceEvent>& events);
// Two frames' events as one frame whose first `older_spawn` spawns are the older frame's (an update the renderer did not simulate).
[[nodiscard]] std::vector<float> merge_gpu_sources(const std::vector<float>& older, std::uint32_t older_spawn, const std::vector<float>& newer);

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
