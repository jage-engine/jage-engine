#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {
struct DependencyObservation;

// The platform-neutral model intermediate: meshes, materials, the node tree, skeletons and clips.

struct Vec2 { float x = 0, y = 0; };
struct Vec3 { float x = 0, y = 0, z = 0; };
struct Vec4 { float x = 0, y = 0, z = 0, w = 1; };
struct Mat4 { float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; };  // column-major

struct ShapeDelta {
    std::uint32_t vertex = 0;
    Vec3 position{}, normal{}, tangent{};
};
struct ShapeFrame {
    std::string name;
    float threshold = 1, initial = 0;
    std::vector<ShapeDelta> deltas;
};
struct MeshPrimitive {
    std::string name;
    std::vector<Vec3> positions;
    std::vector<Vec3> normals;
    std::vector<Vec4> tangents;   // xyz plus handedness in w; generated when the source has none
    std::vector<Vec2> uv0, uv1, uv2, uv3;
    std::vector<Vec4> colors;
    std::vector<std::uint16_t> joints;   // 4 per vertex
    std::vector<float> weights;          // 4 per vertex
    std::vector<std::uint16_t> joints1;  // influences 5 to 8, 4 per vertex; empty for at most 4
    std::vector<float> weights1;
    std::vector<std::uint32_t> indices;  // triangle list
    int material = -1;
    Vec3 bounds_min, bounds_max;
    // the file's hard-edge data for calculated normals, never in the intermediate: per triangle its smoothing groups, per corner its edge to the next corner is hard
    std::vector<std::uint32_t> smoothing_groups;
    std::vector<std::uint8_t> hard_edges;
    std::vector<ShapeFrame> shapes;
    bool generate_lods = true;
};
void remap_shapes(std::span<const ShapeFrame> shapes, std::span<const std::uint32_t> source, MeshPrimitive& out);
struct MeshData { std::string name; std::vector<MeshPrimitive> primitives; };
// The streams of a primitive agree: each attribute is empty or has a value per vertex (4 joints and weights per vertex), and the indices are whole triangles of existing vertices.
[[nodiscard]] bool primitive_consistent(const MeshPrimitive& p) noexcept;

struct TextureRef { std::string image;  // relative source path of the image (sibling file) or an embedded name
    int texcoord = 0;  // the effective UV set (KHR_texture_transform may override the textureInfo's)
    Vec2 uv_offset{0, 0};  // KHR_texture_transform: uv' = offset + R(rotation) * (scale * uv), rotation in radians counter-clockwise
    float uv_rotation = 0;
    Vec2 uv_scale{1, 1}; };
struct MaterialData {
    std::string name;
    Vec4 base_color{1, 1, 1, 1};
    float metallic = 1, roughness = 1;
    Vec3 emissive;
    float normal_scale = 1, occlusion_strength = 1;
    float alpha_cutoff = 0.5f;
    enum class Alpha : std::uint8_t { Opaque, Mask, Blend } alpha = Alpha::Opaque;
    bool double_sided = false;
    bool unlit = false;  // KHR_materials_unlit: the base colour without lighting
    bool vertex_colors = false;  // the vertex colour tints the albedo (a palette material: voxel models)
    bool metallic_map_gray = false;  // the metallic-roughness map is a grayscale metallic map (a third-party FBX ReflectionFactor): roughness from the factor
    TextureRef base_color_texture, metallic_roughness_texture, normal_texture, occlusion_texture, emissive_texture;
    // separate maps a file names (OBJ map_Pr and map_d, FBX transparency): the import combines them into the maps above; not part of the intermediate
    TextureRef roughness_texture, opacity_texture;
};

struct NodeData {
    std::string name;
    int parent = -1;
    std::vector<int> children;
    Vec3 translation;
    Vec4 rotation{0, 0, 0, 1};
    Vec3 scale{1, 1, 1};
    int mesh = -1;
    int skin = -1;
    bool bone = false;  // the file names the node a bone of a skeleton, also where no skin binds it
};
struct SkinData { std::string name; std::vector<int> joints; std::vector<Mat4> inverse_bind; int skeleton_root = -1; };

struct AnimationChannel {
    int node = -1;
    enum class Path : std::uint8_t { Translation, Rotation, Scale, Weights } path = Path::Translation;
    enum class Interpolation : std::uint8_t { Linear, Step, CubicSpline } interpolation = Interpolation::Linear;
    std::vector<float> times;
    std::string shape;          // the shape channel a weights channel moves
    std::vector<float> values;  // 3 per key (translation, scale), 4 (rotation) or one weight; cubic spline: in-tangent, value, out-tangent
};
// A named time of a take, in its seconds: a planted foot, a held grip (manual 32, "Contacts and carrying a clip").
struct TakeMarker { float time = 0; std::string name; };
[[nodiscard]] bool take_markers_from_json(const core::json::Value& v, std::vector<TakeMarker>& out, std::string& error);
[[nodiscard]] core::json::Value take_markers_to_json(const std::vector<TakeMarker>& markers);
// What an import does about the contacts of its takes: nothing, mark them, or mark them and keep them still over the whole take.
enum class ModelContacts : std::uint8_t { Off, Find, Solve };
// A warp window (manual 32, "Motion warping"): scale ranges per axis of the frame where warping begins (x left, y up, z forward).
struct WarpWindow {
    std::string target;
    float start = 0, end = 0;
    float min_scale[3] = {0.5f, 0.5f, 0.5f};
    float max_scale[3] = {2, 2, 2};
    float max_offset = 0.1f;   // metres an axis the clip travels less than 0.1 m along may be moved
    float max_turn = 45;       // degrees the facing may turn beyond the clip's own turn
    std::string pin;
    float pin_offset[3] = {0, 0, 0};
    float pin_start = 0, pin_end = 0;
    float pin_blend = 0.1f;    // seconds the hold takes to grow and to let go
};
// Warp windows as a JSON array of objects (a .clip.json's `warp`, a take's `warp` import setting); refuses unknown keys and bad ranges.
[[nodiscard]] bool warp_windows_from_json(const core::json::Value& v, std::vector<WarpWindow>& out, std::string& error);
[[nodiscard]] core::json::Value warp_windows_to_json(const std::vector<WarpWindow>& windows);
// How a take plays as a clip: looping, the loop pose blend, the normalised cycle offset, what root motion keeps in the pose, the speed;
// root_motion keeps a looping take's root travel for an Animator's root motion, else the import removes it (in place).
struct TakeSettings {
    bool loop = false;
    bool loop_pose = false;
    float cycle_offset = 0;
    bool bake_rotation = false, bake_height = false, bake_xz = false;
    float speed = 1;
    bool root_motion = false;
    std::vector<WarpWindow> warp;
    std::vector<TakeMarker> markers;
    std::optional<int> sample_rate = {};  // absent inherits the model, zero follows the keys
    int model_sample_rate = 0;
};
// What the import decided for a take and why (`asset.settings` `takes[]`): the root node, its travel from first to last key in metres.
struct TakeDecision { std::string reason; int root = -1; Vec3 travel; bool travel_removed = false; };
struct ClipData { std::string name; float duration = 0; std::vector<AnimationChannel> channels; TakeSettings settings; TakeDecision decision; };
struct Model;
// The channels that can hold a take's way: translations of bones, still or not, and moving ones of nodes above bones; else the next best.
[[nodiscard]] std::vector<char> take_way_channels(const Model& m, const ClipData& clip);
// The shallowest node of these (-1: none).
[[nodiscard]] int take_root(const Model& m, const ClipData& clip);
// A cycle: every channel ends on the value it starts with (translation and scale within 1 mm, rotation within half a degree), the root's
// translation aside; `differs` names the first that does not.
[[nodiscard]] bool take_is_cycle(const Model& m, const ClipData& clip, std::string* differs = nullptr);

// A root whose subtree convert_model_space carried into the basis A = scale * rotation: root' = F L A^-1, below it A L A^-1, vertices A v,
// where model importer version 15 had F L and left the subtree as stored (manual 10, "Placed copies after a rebase").
struct RootRebase { int node = -1; float scale = 1; Vec4 rotation{0, 0, 0, 1}; };
// The axes a file declares, each an axis (0 x, 1 y, 2 z) and a sign: JAGE's space is up +Y, front +Z, right-handed with +X (glTF's).
struct ModelAxes { int up = 1, up_sign = 1, front = 2, front_sign = 1, coord = 0, coord_sign = 1; };
struct Model {
    std::vector<MeshData> meshes;
    std::vector<MaterialData> materials;
    std::vector<NodeData> nodes;
    std::vector<int> roots;
    std::vector<SkinData> skins;
    std::vector<ClipData> clips;
    std::vector<std::string> images;  // image sources referenced by materials (relative paths or embedded:<n>)
    std::vector<std::vector<std::uint8_t>> embedded_images;  // bytes of embedded images, by index in `images` order where the name starts with "embedded:"
    std::vector<std::vector<std::string>> image_names;  // per entry of `images`: the paths the file recorded for it (an FBX's RelativeFilename, then its FileName); not part of the intermediate
    struct ExternalFileHash {
        std::string file;
        bool present = false;
        core::Sha256 hash;
    };
    std::vector<std::string> external_files;  // files the loader read beside the source (glTF buffers), relative to its folder; not part of the intermediate
    std::vector<ExternalFileHash> external_file_hashes;  // exact hashes of external_files observed by the loader; not part of the intermediate
    ModelAxes axes;          // as the file declares them (FBX GlobalSettings); not part of the intermediate
    std::optional<ModelAxes> content_axes;  // a frame the writer may keep below its root nodes (Blender's), chosen per root; not part of the intermediate
    std::vector<RootRebase> rebased;         // roots whose subtree changed basis against importer version 15; not part of the intermediate
    double unit_metres = 1;  // metres per unit of the file that the loader applied (FBX: UnitScaleFactor centimetres); not part of the intermediate
    double frame_rate = 0;   // declared frames per second, zero if absent
    std::vector<std::pair<std::string, std::string>> renamed_meshes;  // a mesh's name before model importer version 7 and its name now; not part of the intermediate
    std::size_t dropped_polygons = 0;  // source import report only
    std::vector<std::string> issues;  // what the loader repaired or left out, naming the node, material or accessor; not part of the intermediate
};

inline constexpr std::size_t kMaxGltfElements = std::size_t{1} << 28;  // accessor elements load_gltf reads from one file, all uses
// The version of what load_gltf, load_fbx and apply_model_import_settings make of a file; the import and the clip derivation key it.
inline constexpr std::uint32_t kModelImporterVersion = 28;
inline constexpr std::uint32_t kModelRebaseVersion = 18;  // a cache below it moves placed copies along with the rebased roots

// `base_dir` resolves external buffers and images of .gltf files; a GLB carries its own. A file that requires an extension
// the loader does not implement (Draco, Basis Universal, ...) is refused with an error naming every such extension.
[[nodiscard]] bool load_gltf(std::span<const std::uint8_t> bytes, std::string_view base_dir, Model& out, std::string& error,
                             std::size_t max_elements = kMaxGltfElements);
// The buffer files load_gltf reads beside a .gltf, from the JSON alone (manual 10, "What a key holds").
[[nodiscard]] bool gltf_buffer_files(std::span<const std::uint8_t> bytes, std::vector<std::string>& files, std::string& error);
// The JSON text of a .gltf or a .glb, a view into `bytes`.
[[nodiscard]] bool gltf_json(std::span<const std::uint8_t> bytes, std::string_view& json, std::string& error);
// Binary and ASCII FBX 7.x for purchased packs; converts into the same intermediate (centimetres to metres). ASCII FBX 6.x is refused.
[[nodiscard]] bool load_fbx(std::span<const std::uint8_t> bytes, Model& out, std::string& error);
// Wavefront OBJ with its MTL libraries (manual 10, "Wavefront OBJ"); `read` gets a library's path relative to the OBJ's folder, never one outside it.
using ObjFileReader = std::function<bool(const std::string& relative, std::vector<std::uint8_t>& bytes)>;
[[nodiscard]] bool load_obj(std::span<const std::uint8_t> bytes, const ObjFileReader& read, Model& out, std::string& error);
// The same with the libraries read from `base_dir`, the OBJ's folder.
[[nodiscard]] bool load_obj(std::span<const std::uint8_t> bytes, std::string_view base_dir, Model& out, std::string& error);
// A source model by its bytes and path: FBX by its magic, OBJ by the extension .obj in any case, else glTF (files beside it from its folder).
[[nodiscard]] bool load_model_source(std::span<const std::uint8_t> bytes, std::string_view path, Model& out, std::string& error);
[[nodiscard]] bool is_obj_path(std::string_view path) noexcept;
// Where a model's image lies below `assets_dir`: a recorded path beside the model, then each recorded file name beside it, in Textures/,
// textures/, <model>.fbm/, ../Textures/, then anywhere in assets/ (the nearest folder, sorted order, exact case first); empty when none.
[[nodiscard]] std::string find_model_image(std::string_view assets_dir, std::string_view model_path, std::span<const std::string> recorded, std::vector<std::string>* searched = nullptr, std::vector<std::string>* absent_searched = nullptr, std::string* match_note = nullptr);
// Tangents per MikkTSpace-style accumulation; the bitangent cross(n, t) * w points towards v = 0 (glTF).
void generate_tangents(MeshPrimitive& p);
// How the model import treats normals and tangents: an entry's import settings (manual 10, "Model import settings").
enum class NormalMode : std::uint8_t { Import, Calculate, None };
enum class NormalWeighting : std::uint8_t { Unweighted, Area, Angle, AreaAndAngle };
enum class SmoothingSource : std::uint8_t { PreferGroups, Groups, Angle, None };
enum class TangentMode : std::uint8_t { Import, Calculate, None };
enum class TakeLoop : std::uint8_t { Auto, On, Off };  // Auto: the take loops when it is a cycle (take_is_cycle)
struct TakeImportSettings { std::string take; TakeLoop loop = TakeLoop::Auto; TakeSettings settings; std::optional<ModelContacts> contacts; };  // contacts: the take's own answer, absent: the model's
enum class ModelUnit : std::uint8_t { File, Metre, Centimetre, Millimetre, Inch, Foot };  // what one unit of the file is; File: as it declares
enum class ModelAxesMode : std::uint8_t { File, YUp, ZUp };  // File: the declared axes; YUp: +Y up, +Z front; ZUp: +Z up, -Y front (Max, Maya Z-up)
enum class ModelTexturesMode : std::uint8_t { Import, Skip };  // Skip: ignore external material textures (the game provides its own materials)
enum class ModelFaces : std::uint8_t { File, MatchNormals };  // MatchNormals: a mesh wound against its normals is turned to face outwards
enum class ModelImpostorMode : std::uint8_t { Off, Whole };  // Whole: a prefab or a placed tree made from the model has one impostor for all of it
struct TextureRemap { std::string from; std::string to; };  // maps a recorded texture path or file name to an asset path (empty: skip it)
struct ModelImportSettings {
    NormalMode normals = NormalMode::Import;
    NormalWeighting weighting = NormalWeighting::AreaAndAngle;
    SmoothingSource smoothing = SmoothingSource::PreferGroups;
    float smoothing_angle = 60;  // degrees: an edge between faces whose normals differ by more is hard
    TangentMode tangents = TangentMode::Import;
    std::vector<TakeImportSettings> takes;  // "clips": {"<take>": {"loop": "auto" | true | false, ...}}
    double scale_factor = 1;  // multiplies every length after the unit
    ModelUnit unit = ModelUnit::File;
    ModelAxesMode axes = ModelAxesMode::File;
    std::string rig;  // the rig check's skeleton profile; empty ("auto"): humanoid, an issue only for a rig with hips; "none": no check
    ModelContacts contacts = ModelContacts::Off;
    ModelTexturesMode textures = ModelTexturesMode::Import;
    ModelFaces faces = ModelFaces::File;
    ModelImpostorMode impostor = ModelImpostorMode::Off;
    bool generate_lods = true;
    std::vector<TextureRemap> texture_remap;  // "texture_remap": {"<recorded path or name>": "<assets-relative path>" | "" | null}
    int sample_rate = 0;  // 0 follows the keys, 1 to 240 fixes the rate
};
// The import's combined maps (manual 10, "Combined maps"): each material's opacity map into its base colour map's alpha, its roughness map with its
// metallic map into a glTF-packed metallic-roughness map, each an embedded PNG of the model; a map that does not load is a warning and left out.
void combine_material_maps(Model& m, std::string_view assets_dir, std::string_view model_path, std::vector<std::string>& warnings, const ModelImportSettings* settings = nullptr);
// Calculated normals of one mesh by the settings' weighting, smoothing source and angle, welded across its primitives (Calculate's rule).
void calculate_normals(MeshData& md, const ModelImportSettings& settings);
// What the import does about the contacts of one take: its own setting, else the model's.
[[nodiscard]] ModelContacts contacts_of_take(const ModelImportSettings& s, std::string_view take) noexcept;
[[nodiscard]] bool parse_model_import_settings(const core::json::Value& import_settings, ModelImportSettings& out, std::string& error);
void write_model_import_settings(const ModelImportSettings& settings, core::json::Object& import_settings);
// The model.settings.json files that can configure a model: one per folder from the assets folder down to the model's, present or not.
[[nodiscard]] std::vector<std::string> model_settings_files(std::string_view model_path);
// Their defaults from assets_dir down to model_path, then entry_settings on top (missing files are ignored; malformed fail); `read`: what it read of each.
[[nodiscard]] bool resolve_model_import_settings(std::string_view assets_dir, std::string_view model_path, const core::json::Value* entry_settings, ModelImportSettings& out, std::vector<DependencyObservation>* read, std::string& error);
// Applies the settings to every mesh: faces turn to match the normals; calculated normals smooth over welded positions across the edges the source leaves soft;
// then lengths (unit, scale factor) and axes (convert_model_space), then the takes' settings (a take the model lacks: `warnings`).
void apply_model_import_settings(Model& m, const ModelImportSettings& settings, std::vector<std::string>* warnings = nullptr);
// Converts the model into JAGE's space: a mirror, a scale and the axis rotation are baked into nodes, vertices, skins and clips, so no root keeps
// the exporter's turn or scale (`rebased` lists the roots); `metres` is the scale relative to what the loader applied (manual 10, "Models").
void convert_model_space(Model& m, const ModelAxes& from, double metres);
// The model's rebased roots as the import's metadata "rebased" (null when none): per root its name, basis and transform.
[[nodiscard]] core::json::Value rebased_roots(const Model& m);
// What rebase_placed_model changed in one entity tree: the nodes it rebased, the placed roots it left (a transform of neither import).
struct PlacedRebase { int nodes = 0; std::vector<std::string> left; };
// The placed copies of a model in one entity tree (a scene's or prefab's object file) onto the import `rebased` describes.
[[nodiscard]] PlacedRebase rebase_placed_model(core::json::Value& entity, const core::json::Value& rebased, std::span<const std::string> subasset_ids);
// The axes of a setting (File: the model's declared ones); false: the declared axes do not name three different axes.
[[nodiscard]] bool model_axes_of(const Model& m, ModelAxesMode mode, ModelAxes& out);

// The intermediate on disk: "JAGEMDL1" + JSON header + binary streams.
[[nodiscard]] std::vector<std::uint8_t> serialize_model(const Model& m);
[[nodiscard]] bool deserialize_model(std::span<const std::uint8_t> bytes, Model& out);
// The same; `error` names the header number that no finite float holds.
[[nodiscard]] bool deserialize_model(std::span<const std::uint8_t> bytes, Model& out, std::string& error);
// The intermediate of `m`, or false with the reason when the reader would refuse it (a non-finite number).
[[nodiscard]] bool serialize_model_checked(const Model& m, std::vector<std::uint8_t>& out, std::string& error);
// Repair overflow from the source or import settings and name each repair.
void keep_finite_numbers(Model& m, std::string_view reader);
// Name each mesh whose triangles wind against its normals, so that it shows its inside; the mesh stays as it is. Returns how many.
std::size_t report_reversed_meshes(Model& m, std::string_view reader);
[[nodiscard]] core::json::Value model_summary(const Model& m);  // counts for the metadata

[[nodiscard]] core::json::Value model_report(const Model& m);

// The rig check of a skinned model's import, registered by the animation module with its version, which keys the import
// (manual 32, "Rig check"): `line` is the metadata "rig", a failing check of a body (`body`) a warning of the asset.
struct ModelRigReport { bool ok = false; bool body = false; std::string line; };
using ModelRigCheck = void (*)(const Model& model, std::string_view profile, ModelRigReport& out);
void register_model_rig_check(ModelRigCheck check, std::uint32_t version) noexcept;
// The registered check and its version (0 without one); a unit of its own, so registering pulls in no importer.
[[nodiscard]] ModelRigCheck registered_model_rig_check(std::uint32_t* version = nullptr) noexcept;

// Export (manual 10): glTF 2.0 binary as is (Y up, metres) and FBX 7.4 in centimetres with Y up declared; empty result: inconsistent model, reason in the diagnostics.
struct ExportOptions {
    bool tangents = true;  // glTF: write TANGENT where a primitive has tangents; FBX consumers derive tangents themselves
    std::string_view generator = "JAGE";  // glTF: the asset's generator
    std::vector<std::string>* lost_clips = nullptr;  // glTF: gets the name of each clip that has a channel the file cannot carry
    std::vector<std::string>* lost_shapes = nullptr;  // glTF: gets the name of each mesh with in-between shapes, of which the file carries the last
};
[[nodiscard]] std::vector<std::uint8_t> save_glb(const Model& m, const ExportOptions& o = {});
[[nodiscard]] std::vector<std::uint8_t> save_fbx(const Model& m, const ExportOptions& o = {});

}  // namespace jage::assets

JAGE_FP_STRICT_END
