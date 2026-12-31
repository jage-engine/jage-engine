// The SPIRV-Cross GLSL ES boundary: compiled with exceptions because SPIRV-Cross reports every error by throwing.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <spirv_glsl.hpp>

#include "jage/core/exceptions.hpp"
#include "jage/shaders/compiler.hpp"

#if !JAGE_HAS_EXCEPTIONS
#error "spirv_glsl.cpp is the SPIRV-Cross exception boundary and compiles with exceptions (jage_exception_boundary)"
#endif

namespace jage::shaders {
namespace {

// The engine tables of set 1 at the GL device's slots (manual 07, "Texture slots").
struct EngineTable { const char* name; BindingKind kind; std::uint32_t slot; };
constexpr EngineTable kEngineTables[] = {
    {"JageSlotMap", BindingKind::ConstantBuffer, 0}, {"JageRecordMap", BindingKind::ConstantBuffer, 1}, {"gSlots2D", BindingKind::Texture, 0},
    {"gSlotsCube", BindingKind::Texture, 1}, {"gSlotsArray", BindingKind::Texture, 2}, {"gSlots3D", BindingKind::Texture, 3}, {"gRecords", BindingKind::Texture, 4}};

// The set the slots form declares record buffers in ([vk::binding(slot, 2)]), apart from set 0, so their slots stay as written.
constexpr std::uint32_t kRecordSet = 2;

const EngineTable* engine_table(const std::string& name) {
    for (const EngineTable& t : kEngineTables) if (name == t.name) return &t;
    return nullptr;
}

core::TextureKind texture_kind_of(const spirv_cross::CompilerGLSL& cross, const spirv_cross::SPIRType& t) {
    using S = core::TextureShape;
    using V = core::TextureValue;
    core::TextureKind k;
    if (t.image.dim == spv::Dim2D) k.shape = t.image.ms ? (t.image.arrayed ? S::Texture2DMSArray : S::Texture2DMS) : t.image.arrayed ? S::Texture2DArray : S::Texture2D;
    else if (t.image.dim == spv::Dim3D) k.shape = S::Texture3D;
    else if (t.image.dim == spv::DimCube) k.shape = t.image.arrayed ? S::TextureCubeArray : S::TextureCube;
    else return k;
    const spirv_cross::SPIRType::BaseType value = cross.get_type(t.image.type).basetype;
    k.value = value == spirv_cross::SPIRType::Int ? V::Int : value == spirv_cross::SPIRType::UInt ? V::Uint : value == spirv_cross::SPIRType::Float || value == spirv_cross::SPIRType::Half ? V::Float : V::Unknown;
    return k;
}

// The GL device draws with a first instance and a base vertex of 0 (manual 08, "OpenGL ES device"), so Slang's
// SV_VertexID and SV_InstanceID (VertexIndex - BaseVertex, InstanceIndex - BaseInstance) read the bases as constant 0.
void zero_base_builtins(std::vector<std::uint32_t>& w) {
    constexpr std::uint32_t kHeader = 5;
    std::set<std::uint32_t> bases;
    for (std::size_t i = kHeader; i < w.size() && (w[i] >> 16) != 0;) {
        const std::uint32_t op = w[i] & 0xFFFFu, n = w[i] >> 16;
        if (op == spv::OpDecorate && n >= 4 && w[i + 2] == spv::DecorationBuiltIn && (w[i + 3] == spv::BuiltInBaseVertex || w[i + 3] == spv::BuiltInBaseInstance)) bases.insert(w[i + 1]);
        i += n;
    }
    if (bases.empty()) return;
    // the bases, no longer loaded, leave the module and the entry point's interface, so no declaration of them is emitted
    for (std::size_t i = kHeader; i < w.size() && (w[i] >> 16) != 0;) {
        const std::uint32_t op = w[i] & 0xFFFFu, n = w[i] >> 16;
        const bool base_variable = op == spv::OpVariable && n >= 4 && bases.contains(w[i + 2]);
        if (base_variable || (op == spv::OpDecorate && n >= 4 && w[i + 2] == spv::DecorationBuiltIn && bases.contains(w[i + 1]))) {
            for (std::uint32_t k = 0; k < n; ++k) w[i + k] = (1u << 16) | spv::OpNop;
            i += n;
            continue;
        }
        if (op == spv::OpEntryPoint) {
            std::size_t name_end = i + 3;
            while (name_end < i + n && (w[name_end] >> 24) != 0) ++name_end;
            std::vector<std::uint32_t> kept(w.begin() + static_cast<std::ptrdiff_t>(i), w.begin() + static_cast<std::ptrdiff_t>(name_end + 1));
            for (std::size_t k = name_end + 1; k < i + n; ++k) if (!bases.contains(w[k])) kept.push_back(w[k]);
            kept[0] = (static_cast<std::uint32_t>(kept.size()) << 16) | spv::OpEntryPoint;
            w.erase(w.begin() + static_cast<std::ptrdiff_t>(i), w.begin() + static_cast<std::ptrdiff_t>(i + n));
            w.insert(w.begin() + static_cast<std::ptrdiff_t>(i), kept.begin(), kept.end());
            i += kept.size();
            continue;
        }
        i += n;
    }
    std::map<std::uint32_t, std::uint32_t> zero_of;  // result type -> its new constant 0
    std::size_t first_function = w.size();
    for (std::size_t i = kHeader; i < w.size() && (w[i] >> 16) != 0;) {
        const std::uint32_t op = w[i] & 0xFFFFu, n = w[i] >> 16;
        if (op == spv::OpFunction) { first_function = i; break; }
        i += n;
    }
    for (std::size_t i = first_function; i < w.size() && (w[i] >> 16) != 0;) {
        const std::uint32_t op = w[i] & 0xFFFFu, n = w[i] >> 16;
        if (op == spv::OpLoad && n >= 4 && bases.contains(w[i + 3])) {
            auto [it, fresh] = zero_of.try_emplace(w[i + 1], w[3]);
            if (fresh) ++w[3];
            // the load becomes a copy of the constant, padded with OpNop words where the load had a memory operand
            const std::uint32_t result = w[i + 2];
            w[i] = (4u << 16) | spv::OpCopyObject;
            w[i + 2] = result;
            w[i + 3] = it->second;
            for (std::uint32_t k = 4; k < n; ++k) w[i + k] = (1u << 16) | spv::OpNop;
        }
        i += n;
    }
    std::vector<std::uint32_t> constants;
    for (const auto& [type, id] : zero_of) constants.insert(constants.end(), {(4u << 16) | spv::OpConstant, type, id, 0u});
    w.insert(w.begin() + static_cast<std::ptrdiff_t>(first_function), constants.begin(), constants.end());
}

// OpenGL ES has no conservative depth (GL_EXT_conservative_depth is desktop only): the hint leaves the module
void drop_conservative_depth(std::vector<std::uint32_t>& w) {
    constexpr std::uint32_t kHeader = 5;
    for (std::size_t i = kHeader; i < w.size() && (w[i] >> 16) != 0;) {
        const std::uint32_t op = w[i] & 0xFFFFu, n = w[i] >> 16;
        if (op == spv::OpFunction) return;
        if (op == spv::OpExecutionMode && n >= 3 && (w[i + 2] == spv::ExecutionModeDepthGreater || w[i + 2] == spv::ExecutionModeDepthLess || w[i + 2] == spv::ExecutionModeDepthUnchanged))
            for (std::uint32_t k = 0; k < n; ++k) w[i + k] = (1u << 16) | spv::OpNop;
        i += n;
    }
}

// Words GLSL ES 3.00/3.10 reserves that SPIRV-Cross's own list lets through (The OpenGL ES Shading Language 3.10, sections 3.6 and 3.7)
constexpr std::string_view kEsReserved[] = {"input", "output", "filter", "sizeof", "cast", "namespace", "using", "common", "partition", "active", "superp", "fixed", "half",
                                            "external", "interface", "goto", "inline", "noinline", "this", "template", "typedef", "enum", "union", "class", "asm",
                                            "public", "static", "extern", "volatile", "long", "short", "double", "unsigned", "resource", "sample", "patch", "subroutine",
                                            "packed", "shared", "in", "out", "inout", "uniform", "buffer", "coherent", "restrict", "readonly", "writeonly",
                                            "flat", "smooth", "centroid", "layout", "precision", "highp", "mediump", "lowp", "invariant", "varying", "attribute"};

void rename_es_reserved(spirv_cross::CompilerGLSL& cross) {
    for (std::uint32_t id = 1; id < cross.get_current_id_bound(); ++id) {
        const std::string& name = cross.get_name(id);
        for (const std::string_view r : kEsReserved)
            if (name == r) { cross.set_name(id, name + "_es"); break; }
    }
}

// The indexed form's head in place of the version line SPIRV-Cross wrote
bool apply_indexed_head(std::string& glsl, std::string& diagnostics) {
    constexpr std::string_view kLines[] = {"#version 300 es\n", "#version 310 es\n"};
    for (const std::string_view line : kLines) {
        if (!glsl.starts_with(line)) continue;
        glsl.replace(0, line.size(), kIndexedHead310);
        return true;
    }
    diagnostics = "error: the GLSL ES text does not start with its version line\n";
    return false;
}

std::string names_of(const spirv_cross::Compiler& cross, const spirv_cross::SmallVector<spirv_cross::Resource>& list) {
    std::string s;
    for (const spirv_cross::Resource& r : list) s += (s.empty() ? "" : ", ") + cross.get_name(r.id);
    return s;
}

}  // namespace

bool spirv_to_glsl_es(std::span<const std::uint8_t> spirv, Stage stage, std::uint32_t version, bool indexed_slots, std::string& glsl, std::vector<Binding>& bindings, std::vector<StageOutput>& outputs,
                      std::string& diagnostics) {
    if (spirv.size() % 4 != 0 || spirv.empty()) { diagnostics = "SPIR-V size is not a multiple of four"; return false; }
    try {
        std::vector<std::uint32_t> words(spirv.size() / 4);
        std::memcpy(words.data(), spirv.data(), spirv.size());
        if (stage == Stage::Vertex) zero_base_builtins(words);
        if (stage == Stage::Fragment) drop_conservative_depth(words);
        spirv_cross::CompilerGLSL cross(std::move(words));
        spirv_cross::CompilerGLSL::Options opts;
        opts.es = true;
        opts.version = version;
        opts.vulkan_semantics = false;
        opts.enable_420pack_extension = false;
        opts.emit_push_constant_as_uniform_buffer = true;
        // a local a branch may leave unset starts at zero, so a GLSL compiler never warns that it is read uninitialized
        opts.force_zero_initialized_variables = true;
        opts.vertex.flip_vert_y = true;
        opts.vertex.fixup_clipspace = true;
        opts.vertex.support_nonzero_base_instance = false;
        opts.fragment.default_float_precision = spirv_cross::CompilerGLSL::Options::Highp;
        opts.fragment.default_int_precision = spirv_cross::CompilerGLSL::Options::Highp;
        cross.set_common_options(opts);
        spirv_cross::ShaderResources res = cross.get_shader_resources();
        // a draw on GL reads no storage buffer and writes no image: records are textures (manual 07, "Records")
        if (stage != Stage::Compute && (!res.storage_buffers.empty() || !res.storage_images.empty())) {
            diagnostics = "error: the GL graphics stages read no storage buffer and write no image; the entry declares " +
                          names_of(cross, res.storage_buffers) + (res.storage_buffers.empty() || res.storage_images.empty() ? "" : ", ") + names_of(cross, res.storage_images) +
                          " (manual 07, \"Records\": read records through rhi/records.slang)\n";
            return false;
        }
        // a texture read without a sampler takes a dummy one, then every image and sampler pair becomes one combined sampler
        const spirv_cross::VariableID dummy = cross.build_dummy_sampler_for_combined_images();
        cross.build_combined_image_samplers();
        if (stage == Stage::Compute) {
            std::map<std::uint32_t, std::uint64_t> orig_key;
            auto key_of = [&](spirv_cross::ID id) -> std::uint64_t {
                if (const auto it = orig_key.find(id); it != orig_key.end()) return it->second;
                const std::uint64_t k = (static_cast<std::uint64_t>(cross.get_decoration(id, spv::DecorationDescriptorSet)) << 32) |
                                        cross.get_decoration(id, spv::DecorationBinding);
                orig_key[id] = k;
                return k;
            };
            auto resource_name = [&](const spirv_cross::Resource& r) -> std::string {
                std::string n = cross.get_name(r.id);
                if (n.empty()) n = r.name;
                if (n.empty()) n = cross.get_fallback_name(r.id);
                return n;
            };
            auto array_count = [&](const spirv_cross::Resource& r) -> std::uint32_t {
                const spirv_cross::SPIRType& t = cross.get_type(r.type_id);
                if (t.array.empty()) return 1u;
                return t.array_size_literal[0] ? t.array[0] : 1u;
            };
            std::map<std::string, std::uint32_t> sampler_slots;
            for (const Binding& b : bindings) if (b.kind == BindingKind::Sampler) sampler_slots.try_emplace(b.name, b.slot);
            std::vector<Binding> out;
            std::vector<std::pair<std::size_t, spirv_cross::ID>> name_ids;
            // an engine table keeps the device's slot in set 1 and takes no parameter slot; a resource of another set under its name fails the compile
            bool misnamed = false;
            const auto engine_binding = [&](const std::string& name, std::uint64_t key, spirv_cross::ID id, spirv_cross::ID name_id, std::uint32_t count, std::uint32_t size) {
                const EngineTable* t = engine_table(name);
                if (t == nullptr) return false;
                if ((key >> 32) != 1) {
                    diagnostics = "error: the resource " + name + " of set " + std::to_string(key >> 32) + " takes the name of an engine table; rename it (manual 07, \"Records\")\n";
                    misnamed = true;
                    return true;
                }
                cross.unset_decoration(id, spv::DecorationDescriptorSet);
                cross.unset_decoration(id, spv::DecorationBinding);
                Binding b;
                b.name = name;
                b.kind = t->kind;
                b.set = 1;
                b.slot = t->slot;
                b.count = count;
                b.size = t->kind == BindingKind::Texture ? count : size;
                b.writable = false;
                name_ids.emplace_back(out.size(), name_id);
                out.push_back(std::move(b));
                return true;
            };
            {
                std::vector<std::pair<std::uint64_t, const spirv_cross::Resource*>> order;
                for (const auto* list : {&res.uniform_buffers, &res.push_constant_buffers})
                    for (const spirv_cross::Resource& r : *list) order.emplace_back(key_of(r.id), &r);
                std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
                    return a.first != b.first ? a.first < b.first : a.second->id < b.second->id;
                });
                std::uint32_t slot = 0;
                for (const auto& [k, r] : order) {
                    const std::string name = resource_name(*r);
                    const std::uint32_t size = static_cast<std::uint32_t>(cross.get_declared_struct_size(cross.get_type(r->base_type_id)));
                    cross.set_name(r->base_type_id, name);
                    cross.set_name(r->id, name + "_v");
                    if (engine_binding(name, k, r->id, r->base_type_id, 1, size)) continue;
                    cross.unset_decoration(r->id, spv::DecorationDescriptorSet);
                    cross.set_decoration(r->id, spv::DecorationBinding, slot);
                    Binding b;
                    b.name = name;
                    b.kind = name == "gPush" ? BindingKind::PushConstant : BindingKind::ConstantBuffer;
                    b.set = 0;
                    b.slot = slot;
                    b.count = array_count(*r);
                    b.size = size;
                    b.writable = false;
                    name_ids.emplace_back(out.size(), r->base_type_id);
                    out.push_back(std::move(b));
                    slot += out.back().count;
                }
            }
            {
                std::vector<std::pair<std::uint64_t, const spirv_cross::Resource*>> order;
                for (const spirv_cross::Resource& r : res.storage_buffers) order.emplace_back(key_of(r.id), &r);
                std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
                    return a.first != b.first ? a.first < b.first : a.second->id < b.second->id;
                });
                std::uint32_t slot = 0;
                for (const auto& [k, r] : order) {
                    (void)k;
                    const std::string name = resource_name(*r);
                    const bool ro = cross.get_buffer_block_flags(r->id).get(spv::DecorationNonWritable);
                    cross.set_name(r->base_type_id, name + "_block");
                    cross.set_name(r->id, name);
                    cross.unset_decoration(r->id, spv::DecorationDescriptorSet);
                    cross.set_decoration(r->id, spv::DecorationBinding, slot);
                    Binding b;
                    b.name = name;
                    b.kind = BindingKind::StorageBuffer;
                    b.set = 0;
                    b.slot = slot;
                    b.count = array_count(*r);
                    b.size = 0;
                    b.writable = !ro;
                    name_ids.emplace_back(out.size(), r->id);
                    out.push_back(std::move(b));
                    slot += out.back().count;
                }
            }
            {
                std::vector<std::pair<std::uint64_t, const spirv_cross::Resource*>> order;
                for (const spirv_cross::Resource& r : res.storage_images) order.emplace_back(key_of(r.id), &r);
                std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
                    return a.first != b.first ? a.first < b.first : a.second->id < b.second->id;
                });
                std::uint32_t slot = 0;
                for (const auto& [k, r] : order) {
                    (void)k;
                    const std::string name = resource_name(*r);
                    cross.set_name(r->id, name);
                    cross.unset_decoration(r->id, spv::DecorationDescriptorSet);
                    cross.set_decoration(r->id, spv::DecorationBinding, slot);
                    Binding b;
                    b.name = name;
                    b.kind = BindingKind::StorageTexture;
                    b.set = 0;
                    b.slot = slot;
                    b.count = array_count(*r);
                    b.size = 0;
                    b.writable = !cross.has_decoration(r->id, spv::DecorationNonWritable);
                    b.texture = texture_kind_of(cross, cross.get_type(r->base_type_id));
                    name_ids.emplace_back(out.size(), r->id);
                    out.push_back(std::move(b));
                    slot += out.back().count;
                }
            }
            {
                struct ComboOrder {
                    std::uint64_t img_key = 0, smp_key = 0;
                    spirv_cross::VariableID combined_id = 0, image_id = 0, sampler_id = 0;
                };
                std::vector<ComboOrder> order;
                for (const spirv_cross::CombinedImageSampler& c : cross.get_combined_image_samplers())
                    order.push_back(ComboOrder{key_of(c.image_id), key_of(c.sampler_id), c.combined_id, c.image_id, c.sampler_id});
                std::sort(order.begin(), order.end(), [](const ComboOrder& a, const ComboOrder& b) {
                    if (a.img_key != b.img_key) return a.img_key < b.img_key;
                    if (a.smp_key != b.smp_key) return a.smp_key < b.smp_key;
                    return a.combined_id < b.combined_id;
                });
                std::uint32_t slot = 0;
                std::map<std::string, std::uint32_t> name_counts;
                for (const ComboOrder& c : order) {
                    std::string name = cross.get_name(c.image_id);
                    if (name.empty()) name = cross.get_fallback_name(c.image_id);
                    if (engine_table(name) != nullptr && name_counts[name]++ == 0) {
                        const spirv_cross::SPIRType& type = cross.get_type_from_variable(c.combined_id);
                        cross.set_name(c.combined_id, name);
                        (void)engine_binding(name, c.img_key, c.combined_id, c.combined_id, type.array.empty() || !type.array_size_literal[0] ? 1u : type.array[0], 0);
                        continue;
                    }
                    const std::uint32_t seen = name_counts[name]++;
                    if (seen > 0) name += "_" + std::to_string(seen);
                    const std::string sampler = c.sampler_id == dummy ? std::string() : cross.get_name(c.sampler_id);
                    cross.set_name(c.combined_id, name);
                    cross.unset_decoration(c.combined_id, spv::DecorationDescriptorSet);
                    cross.set_decoration(c.combined_id, spv::DecorationBinding, slot);
                    Binding b;
                    b.name = name;
                    b.kind = BindingKind::Texture;
                    b.set = 0;
                    b.slot = slot++;
                    b.count = 1;
                    b.size = 0;
                    b.writable = false;
                    const auto sit = sampler_slots.find(sampler);
                    b.sampler_slot = sit != sampler_slots.end() ? sit->second : kNoSamplerSlot;
                    b.texture = texture_kind_of(cross, cross.get_type_from_variable(c.combined_id));
                    name_ids.emplace_back(out.size(), c.combined_id);
                    out.push_back(std::move(b));
                }
            }
            // the slot arrays are combined samplers in the module already: the engine's by their table, a family's as parameter textures after the pairs
            {
                std::uint32_t slot = 0;
                for (const Binding& b : out) if (b.kind == BindingKind::Texture && b.set == 0) slot = std::max(slot, b.slot + 1);
                for (const spirv_cross::Resource& r : res.sampled_images) {
                    const std::string name = resource_name(r);
                    if (engine_binding(name, key_of(r.id), r.id, r.id, array_count(r), 0)) continue;
                    cross.set_name(r.id, name);
                    cross.unset_decoration(r.id, spv::DecorationDescriptorSet);
                    cross.set_decoration(r.id, spv::DecorationBinding, slot);
                    Binding b;
                    b.name = name;
                    b.kind = BindingKind::Texture;
                    b.set = 0;
                    b.slot = slot;
                    b.count = array_count(r);
                    b.size = 0;
                    b.writable = false;
                    b.texture = texture_kind_of(cross, cross.get_type(r.base_type_id));
                    slot += b.count;
                    name_ids.emplace_back(out.size(), r.id);
                    out.push_back(std::move(b));
                }
            }
            if (misnamed) return false;
            rename_es_reserved(cross);
            glsl = cross.compile();
            if (indexed_slots && !apply_indexed_head(glsl, diagnostics)) return false;
            for (const auto& [idx, id] : name_ids) out[idx].name = cross.get_name(id);
            outputs.clear();
            bindings = std::move(out);
            return true;
        }
        struct Pair { std::string texture, sampler; spirv_cross::VariableID combined; };
        std::vector<Pair> pairs;
        std::map<std::string, std::uint32_t> uses;
        for (const spirv_cross::CombinedImageSampler& c : cross.get_combined_image_samplers()) {
            const std::string texture = cross.get_name(c.image_id);
            const std::string sampler = c.sampler_id == dummy ? std::string() : cross.get_name(c.sampler_id);
            cross.set_name(c.combined_id, ++uses[texture] == 1 ? texture : texture + "_" + (sampler.empty() ? std::string("fetch") : sampler));
            pairs.push_back(Pair{texture, sampler, c.combined_id});
        }
        // a uniform block's GL-visible name is its block name: the Slang variable's name; the instance takes a suffix
        std::vector<std::pair<std::string, spirv_cross::TypeID>> blocks;
        for (const auto* list : {&res.uniform_buffers, &res.push_constant_buffers}) {
            for (const spirv_cross::Resource& r : *list) {
                const std::string name = cross.get_name(r.id);
                cross.set_name(r.base_type_id, name);
                cross.set_name(r.id, name + "_v");
                blocks.emplace_back(name, r.base_type_id);
            }
        }
        // OpenGL ES 3.00 matches varyings by name, so both stages name them by location
        auto rename_varyings = [&](const spirv_cross::SmallVector<spirv_cross::Resource>& list) {
            for (const spirv_cross::Resource& r : list)
                if (cross.has_decoration(r.id, spv::DecorationLocation)) cross.set_name(r.id, "jage_var_" + std::to_string(cross.get_decoration(r.id, spv::DecorationLocation)));
        };
        if (stage == Stage::Vertex) rename_varyings(res.stage_outputs);
        if (stage == Stage::Fragment) rename_varyings(res.stage_inputs);
        rename_es_reserved(cross);
        glsl = cross.compile();
        if (indexed_slots && !apply_indexed_head(glsl, diagnostics)) return false;
        outputs.clear();
        if (stage == Stage::Fragment) {
            for (const spirv_cross::Resource& r : res.stage_outputs) {
                StageOutput o;
                o.name = cross.get_name(r.id);
                if (o.name.empty()) o.name = "_" + std::to_string(static_cast<std::uint32_t>(r.id));
                o.location = cross.has_decoration(r.id, spv::DecorationLocation) ? cross.get_decoration(r.id, spv::DecorationLocation) : 0u;
                o.components = cross.get_type(r.type_id).vecsize;
                outputs.push_back(std::move(o));
            }
        }
        // the reflection names what GL sees: blocks and combined samplers by their final names, the engine tables at the device's slots
        std::map<std::string, std::uint32_t> sampler_slots;
        for (const Binding& b : bindings) if (b.kind == BindingKind::Sampler) sampler_slots.try_emplace(b.name, b.slot);
        std::vector<Binding> gl;
        for (Binding b : bindings) {
            if (const EngineTable* t = engine_table(b.name)) {
                if (b.set != 1) {
                    diagnostics = "error: the resource " + b.name + " of set " + std::to_string(b.set) + " takes the name of an engine table; rename it (manual 07, \"Records\")\n";
                    return false;
                }
                b.set = 1;
                b.kind = t->kind;
                b.slot = t->slot;
                if (b.kind == BindingKind::Texture) b.size = b.count;
            } else if (b.kind == BindingKind::StorageBuffer && b.set == kRecordSet) {
                b.set = 0;  // a record buffer: its slot indexes JageRecordMap
            } else if (b.kind == BindingKind::Texture) {
                bool read = false;
                for (const Pair& pair : pairs) {
                    if (pair.texture != b.name) continue;
                    Binding combined = b;
                    combined.name = cross.get_name(pair.combined);
                    const auto slot = sampler_slots.find(pair.sampler);
                    combined.sampler_slot = slot != sampler_slots.end() ? slot->second : kNoSamplerSlot;
                    gl.push_back(std::move(combined));
                    read = true;
                }
                if (read) continue;
            }
            if (b.name == "gPush") b.kind = BindingKind::PushConstant;
            if (b.kind == BindingKind::ConstantBuffer || b.kind == BindingKind::PushConstant)
                for (const auto& [name, type] : blocks) if (name == b.name) b.name = cross.get_name(type);
            gl.push_back(std::move(b));
        }
        // set 0's buffers share one slot space on GL; the reflection gave the constant buffers slots no storage or record buffer holds
        std::map<std::uint32_t, std::string> buffer_slots;
        for (const Binding& b : gl) {
            if (b.set != 0 || (b.kind != BindingKind::StorageBuffer && b.kind != BindingKind::ConstantBuffer)) continue;
            const auto [it, fresh] = buffer_slots.try_emplace(b.slot, b.name);
            if (!fresh) {
                diagnostics = "error: the parameter buffers " + it->second + " and " + b.name + " share the slot " + std::to_string(b.slot) + " of set 0 (manual 07, \"Records\")\n";
                return false;
            }
        }
        for (const auto& [slot, name] : buffer_slots) {
            if (slot < kMaxParameterBuffers) continue;
            diagnostics = "error: the parameter buffer " + name + " takes the slot " + std::to_string(slot) + " of set 0; a GL program has " + std::to_string(kMaxParameterBuffers) + " (manual 07, \"Records\")\n";
            return false;
        }
        bindings = std::move(gl);
        return true;
    } catch (const spirv_cross::CompilerError& e) {
        diagnostics = std::string("SPIRV-Cross: ") + e.what();
        return false;
    } catch (const std::exception& e) {
        diagnostics = std::string("SPIRV-Cross: ") + e.what();
        return false;
    } catch (...) {
        diagnostics = "SPIRV-Cross: an exception of an unknown type";
        return false;
    }
}

}  // namespace jage::shaders
