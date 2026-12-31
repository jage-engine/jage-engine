#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The VFX graph compiler (manual chapter 49, "Compiling"): passes 1 to 5 lower a graph to one typed program per system.
namespace jage::vfx::graph {

inline constexpr std::uint32_t kCompilerVersion = 5;
inline constexpr std::uint32_t kTableSamples = 32;
inline constexpr std::uint32_t kNoRegister = 0xffffffffu;
inline constexpr std::uint32_t kMaxDataDepth = 256;  // operators on the longest path of data edges into a node

enum class Base : std::uint8_t { Float, Int, Uint, Bool };
[[nodiscard]] std::string_view base_name(Base b) noexcept;
// A register's type: a base and a width (1 to 16 lanes: vectors, shapes, matrices); width 0 for ops without a result.
struct RegType {
    Base base = Base::Float;
    std::uint8_t width = 1;
    bool operator==(const RegType&) const = default;
};
enum class Rate : std::uint8_t { Constant, Frame, Particle };
[[nodiscard]] std::string_view rate_name(Rate r) noexcept;

// The operations of a program. Each has one Slang text (GPU form) and one interpreter function (CPU form).
inline constexpr std::uint32_t kGustRowCount = 7;  // GustRow's: gusts.slang's rows to the seeds, then the ground's exposure at the effect
enum class Opcode : std::uint16_t {
    Const, LoadProperty, LoadFrame, AssetHandle, LoadAttribute, StoreAttribute, LoadSource, LoadAlive, Kill, Cull,
    DeltaTime, TotalTime, ParticleTotalTime, SystemSeed, ParticleId, ParticleSeed, SpawnIndex, SpawnCount, SpawnTime, StripIndex, IndexInStrip,
    LocalToWorld, WorldToLocal, ViewMatrix, Camera,
    Add, Sub, Mul, Div, Mod, Neg, Rcp, Pow, Sqrt, Exp, Exp2, Log, Log2, Log10, Min, Max, Clamp, Saturate, Abs, Sign, Floor, Ceil, Round, Frac,
    Lerp, Smoothstep, Sin, Cos, Tan, Asin, Acos, Atan, Atan2,
    CmpEq, CmpNe, CmpLt, CmpLe, CmpGt, CmpGe, And, Or, Xor, Not, Select,
    BitAnd, BitOr, BitXor, BitNot, Shl, Shr,
    Convert, Slice, Insert, Construct, Swizzle, Dot, Cross, Length, Normalize, Distance, Rotate2D, Rotate3D, LookAt,
    TransformPosition, TransformDirection, TransformVector,
    Random, RandomDirection, Noise, CurlNoise, FieldNoise,
    SampleCurve, SampleGradient, SampleTexture2D, SampleTexture3D, SampleCubemap, SampleMap, SampleMesh, SampleSkinnedMesh, SampleSdf, SamplePointCache,
    SampleSceneDepth, SampleSceneColor, SampleVectorField,
    SampleShape, Sequential, PositionMesh, PositionSkinnedMesh, PositionSdf, PositionPointCache, PositionDepth,
    Collide, Inside, Conform, Orient, CameraFade, TriggerEvent, WriteRecord,
    GustRow, SceneWind,
};
struct OpInfo {
    std::string_view name;
    std::uint8_t min_args = 0, max_args = 0;
    Rate rate = Rate::Constant;  // the least rate of its result: Frame for frame inputs, Particle for particle inputs
    bool foldable = false;       // evaluated by the compiler when every argument is a constant
    bool cpu_form = true;
};
[[nodiscard]] std::span<const OpInfo> opcode_table() noexcept;
[[nodiscard]] const OpInfo& op_info(Opcode op) noexcept;

// One operation: its result is the register of its index in the section (SSA); `imm` and `imm2` are operation parameters.
struct Op {
    Opcode code = Opcode::Const;
    RegType type{Base::Float, 0};
    std::vector<std::uint32_t> args;
    std::uint32_t imm = 0, imm2 = 0;
    std::string node;  // the graph node it came from, empty for implicit steps
};
struct Section {
    std::vector<Op> ops;
};

struct Constant {
    RegType type;
    std::vector<double> value;  // canonical numbers; ints and bools exact
};

// A stored attribute's place: rows of float4 per slot, first fit by width.
struct StoredAttribute {
    std::string name;
    RegType type;
    std::uint32_t row = 0, lane = 0;
};
struct Layout {
    std::vector<StoredAttribute> attributes;  // standard ones in table order, then custom ones by name
    std::uint32_t rows = 0;
};

// The property block: properties first, then the per-frame expressions, in float4 slots.
struct PropertySlot {
    std::string id, name;
    PropertyType type = PropertyType::Float;
    std::uint32_t slot = 0, lane = 0, width = 0;  // width 0: a curve or gradient (its table) or none
    std::int32_t table = -1;
};
struct FrameValue {
    std::uint32_t reg = 0;  // the frame section's register
    std::uint32_t slot = 0, lane = 0, width = 0;
};
struct PropertyBlock {
    std::vector<PropertySlot> properties;
    std::vector<FrameValue> frame_values;
    std::uint32_t slots = 0;
};

// A curve or gradient sampled at kTableSamples times from 0 to 1, as gTables holds them; a property's table follows overrides.
struct Table {
    bool gradient = false;
    std::string property;      // the property id that feeds it, empty for a literal
    std::string node;
    std::vector<float> samples;  // kTableSamples floats, or kTableSamples linear RGBA
    float bound = 0;             // the largest absolute value the curve or gradient takes, not only at the samples
};

// A ShaderGraphProperty block of an output: the shader graph property it sets and the frame register of its value.
struct ShaderValue {
    std::string node, reference;
    PortType type = PortType::Float;  // float, vector2 to vector4, color or texture2d
    std::uint32_t reg = kNoRegister;
};
struct OutputProgram {
    std::string node, kind;
    core::json::Value settings;  // the output context's settings, canonical
    std::string alignment;       // an expansion alignment, or "axes" when the record carries Orient's axes
    std::vector<std::uint32_t> inputs;  // frame section registers of the output's ports
    std::vector<ShaderValue> shader_values;  // in block order
    Section ops;
};
// A GPU event the system writes: its trigger block, the child system and the attributes the child reads as source.
struct EventOutput {
    std::string trigger, gpu_event;
    std::uint32_t child = 0;
    std::uint32_t count_reg = kNoRegister;  // the GPUEvent's count per event in the frame section
    std::vector<std::string> attributes;
};
struct SystemProgram {
    std::string initialize, update, name;
    core::json::Value settings;  // the Initialize context's settings, canonical
    std::vector<std::uint32_t> inputs;  // frame section registers of the Initialize's ports
    Space space = Space::Local;
    std::uint32_t capacity = 0;
    Layout layout;
    Section initialize_ops, update_ops;
    std::vector<OutputProgram> outputs;
    std::vector<std::string> source_attributes;  // read through LoadSource, in its imm order
    std::vector<EventOutput> events;
    bool immortal = false;
    double max_lifetime = 0;  // seconds, the bound every lifetime is clamped to
    std::vector<TierOverride> tiers;
};
struct SpawnBlock {
    std::string node, kind, attribute;
    core::json::Value settings;
    std::vector<std::uint32_t> inputs;  // frame section registers, one per port
};
struct SpawnProgram {
    std::string node, kind;  // a Spawn or an Event context
    core::json::Value settings;
    std::vector<std::uint32_t> inputs;  // frame section registers of the context's ports
    std::vector<SpawnBlock> blocks;
    std::vector<std::string> starts, stops, targets;  // flow sources into slot 0 and 1, flow targets
};

struct Program {
    std::string effect;
    core::ContentHash key;  // the document's bytes and kCompilerVersion
    std::vector<Constant> constants;
    std::vector<std::string> assets;  // asset references AssetHandle names, sorted
    std::vector<PortType> asset_types;  // per asset: the port type it feeds (texture2d, mesh, ...)
    Section frame;                    // once per frame on the CPU, results into the property block
    PropertyBlock properties;
    std::vector<Table> tables;
    std::vector<SpawnProgram> spawners;
    std::vector<SystemProgram> systems;
    bool stop_finite = false;
    double stop_bound = 0;      // seconds from play to the last particle's death when stop_finite
    double emission_bound = 0;  // seconds from play to the last spawn when stop_finite
    double lifetime_chain = 0;  // the longest chain of max_lifetime through GPU events: a stop's last particle dies within it
    std::vector<Issue> issues;
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] std::string write() const;  // the derivation's bytes: equal documents give equal bytes
};

struct CompileOptions {
    const SubgraphResolver* subgraphs = nullptr;
    std::string_view profile;  // as validate's
};
// The document's bytes, kCompilerVersion and the bytes of every sub-graph the resolver gives, by reference.
[[nodiscard]] core::ContentHash derivation_key(const Graph& g, const CompileOptions& options = {});
// Lowers every system; false when an issue is an error or an unsupported kind (the program holds what compiled).
[[nodiscard]] bool compile(const Graph& g, const CompileOptions& options, Program& out);

// Pass 4 (strict, jage_vfx_stop): lifetime bounds per system and the effect's stop bound by interval arithmetic.
struct Interval {
    double lo = 0, hi = 0;
};
[[nodiscard]] bool bound_program(const Graph& g, Program& p);

// The samples of a curve and of a gradient (gTables' layout) and their bounds.
[[nodiscard]] std::vector<float> sample_curve_table(std::span<const CurveKey> keys);
[[nodiscard]] std::vector<float> sample_gradient_table(const GradientKeys& g);
[[nodiscard]] float curve_table_bound(std::span<const CurveKey> keys) noexcept;
[[nodiscard]] float gradient_table_bound(const GradientKeys& g) noexcept;

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
