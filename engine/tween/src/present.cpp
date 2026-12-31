// Presentation-tier writers for PropertyBlock, RuntimeMaterial and audio buses/parameters (jage_tween_present).
#include "jage/tween/present.hpp"

#include <cstring>
#include <mutex>
#include <unordered_map>

#include "jage/audio/audio.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::tween::present {
namespace {

struct Registry {
    std::mutex mu;
    std::unordered_map<std::uint64_t, renderer::PropertyBlock*> blocks;
    std::unordered_map<std::uint64_t, renderer::RuntimeMaterial*> materials;
    audio::Engine* audio_engine = nullptr;
};

Registry& reg() {
    static auto* r = new Registry();
    return *r;
}

std::uint32_t abi_kind(PropertyKind k) noexcept {
    switch (k) {
        case PropertyKind::Float: return JAGE_MATERIAL_FLOAT;
        case PropertyKind::Color: return JAGE_MATERIAL_COLOR;
        case PropertyKind::Vector: return JAGE_MATERIAL_VECTOR;
    }
    return JAGE_MATERIAL_FLOAT;
}

bool write_property_block(ecs::World* world, std::uint64_t target, PropertyKind kind, std::string_view name, const float* v) {
    renderer::PropertyBlock* direct = nullptr;
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        if (const auto it = reg().blocks.find(target); it != reg().blocks.end()) direct = it->second;
    }
    if (direct != nullptr) {
        if (kind == PropertyKind::Float) direct->set_float(name, v[0]);
        else if (kind == PropertyKind::Color) direct->set_color(name, schema::Color{v[0], v[1], v[2], v[3]});
        else direct->set_vector(name, schema::Vec4{v[0], v[1], v[2], v[3]});
        return true;
    }
    if (world == nullptr) return false;
    const JageApi& api = scripting::api();
    if (api.renderer_property_block_set == nullptr) return false;
    return api.renderer_property_block_set(scripting::handle(*world), target, abi_kind(kind), name.data(), static_cast<std::uint32_t>(name.size()), v, 0) != 0;
}

bool read_property_block(ecs::World* world, std::uint64_t target, PropertyKind kind, std::string_view name, float* out) {
    renderer::PropertyBlock* direct = nullptr;
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        if (const auto it = reg().blocks.find(target); it != reg().blocks.end()) direct = it->second;
    }
    if (direct != nullptr) {
        const auto it = direct->values().find(name);
        if (it == direct->values().end()) return false;
        if (kind == PropertyKind::Float) {
            if (const auto* f = std::get_if<float>(&it->second)) { out[0] = *f; return true; }
        } else if (kind == PropertyKind::Color) {
            if (const auto* c = std::get_if<schema::Color>(&it->second)) { out[0] = c->r; out[1] = c->g; out[2] = c->b; out[3] = c->a; return true; }
        } else {
            if (const auto* vec = std::get_if<schema::Vec4>(&it->second)) { out[0] = vec->x; out[1] = vec->y; out[2] = vec->z; out[3] = vec->w; return true; }
        }
        return false;
    }
    if (world == nullptr) return false;
    const JageApi& api = scripting::api();
    if (api.renderer_property_block_snapshot == nullptr || api.memory_free == nullptr) return false;
    void* raw = nullptr;
    const std::uint64_t bytes = api.renderer_property_block_snapshot(scripting::handle(*world), target, &raw);
    if (raw == nullptr || bytes < sizeof(std::uint32_t)) {
        if (raw != nullptr) api.memory_free(raw);
        return false;
    }
    const auto* p = static_cast<const std::uint8_t*>(raw);
    const std::uint8_t* const end = p + bytes;
    std::uint32_t count = 0;
    std::memcpy(&count, p, sizeof count);
    p += sizeof count;
    const std::uint32_t want_kind = abi_kind(kind);
    bool found = false;
    for (std::uint32_t i = 0; i < count && p + 8 <= end; ++i) {
        std::uint32_t entry_kind = 0, name_len = 0;
        std::memcpy(&entry_kind, p, 4);
        std::memcpy(&name_len, p + 4, 4);
        p += 8;
        if (static_cast<std::size_t>(end - p) < name_len) break;
        const std::string_view entry_name(reinterpret_cast<const char*>(p), name_len);
        p += name_len;
        const std::size_t val_size = entry_kind == JAGE_MATERIAL_FLOAT ? 4u
                                   : (entry_kind == JAGE_MATERIAL_COLOR || entry_kind == JAGE_MATERIAL_VECTOR) ? 16u
                                   : entry_kind == JAGE_MATERIAL_TEXTURE ? 8u : 0u;
        if (val_size == 0 || static_cast<std::size_t>(end - p) < val_size) break;
        if (entry_kind == want_kind && entry_name == name) {
            std::memcpy(out, p, val_size);
            found = true;
            break;
        }
        p += val_size;
    }
    api.memory_free(raw);
    return found;
}

bool write_material(std::uint64_t target, PropertyKind kind, std::string_view name, const float* v) {
    renderer::RuntimeMaterial* direct = nullptr;
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        if (const auto it = reg().materials.find(target); it != reg().materials.end()) direct = it->second;
    }
    if (direct != nullptr) {
        if (kind == PropertyKind::Float) return direct->set_float(name, v[0]);
        if (kind == PropertyKind::Color) return direct->set_color(name, schema::Color{v[0], v[1], v[2], v[3]});
        return direct->set_vector(name, schema::Vec4{v[0], v[1], v[2], v[3]});
    }
    const JageApi& api = scripting::api();
    if (api.material_set == nullptr) return false;
    return api.material_set(target, abi_kind(kind), name.data(), static_cast<std::uint32_t>(name.size()), v) != 0;
}

bool read_material(std::uint64_t target, PropertyKind kind, std::string_view name, float* out) {
    renderer::RuntimeMaterial* direct = nullptr;
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        if (const auto it = reg().materials.find(target); it != reg().materials.end()) direct = it->second;
    }
    if (direct != nullptr) {
        if (kind == PropertyKind::Float) return direct->get_float(name, out[0]);
        if (kind == PropertyKind::Color) {
            schema::Color c{};
            if (!direct->get_color(name, c)) return false;
            out[0] = c.r; out[1] = c.g; out[2] = c.b; out[3] = c.a;
            return true;
        }
        schema::Vec4 vec{};
        if (!direct->get_vector(name, vec)) return false;
        out[0] = vec.x; out[1] = vec.y; out[2] = vec.z; out[3] = vec.w;
        return true;
    }
    const JageApi& api = scripting::api();
    if (api.material_get == nullptr) return false;
    return api.material_get(target, abi_kind(kind), name.data(), static_cast<std::uint32_t>(name.size()), out) != 0;
}

bool write_audio_bus(std::uint32_t bus_id, float volume) {
    audio::Engine* direct = nullptr;
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        direct = reg().audio_engine;
    }
    if (direct != nullptr) {
        direct->set_bus_volume(bus_id, volume);
        return true;
    }
    const JageApi& api = scripting::api();
    if (api.audio_bus_set == nullptr) return false;
    return api.audio_bus_set(bus_id, JAGE_AUDIO_BUS_VOLUME, volume) != 0;
}

bool read_audio_bus(std::uint32_t bus_id, float* out) {
    audio::Engine* direct = nullptr;
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        direct = reg().audio_engine;
    }
    if (direct != nullptr) {
        const auto all = direct->buses();
        if (bus_id < all.size()) { *out = all[bus_id].volume; return true; }
        return false;
    }
    const JageApi& api = scripting::api();
    if (api.audio_bus_get == nullptr) return false;
    return api.audio_bus_get(bus_id, JAGE_AUDIO_BUS_VOLUME, out) != 0;
}

bool write_audio_param(std::string_view name, float value) {
    audio::Engine* direct = nullptr;
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        direct = reg().audio_engine;
    }
    if (direct != nullptr) return direct->set_parameter(name, value, 0.0);
    const JageApi& api = scripting::api();
    if (api.audio_parameter_set == nullptr) return false;
    return api.audio_parameter_set(name.data(), static_cast<std::uint32_t>(name.size()), value, 0.0f) != 0;
}

bool read_audio_param(std::string_view name, float* out) {
    audio::Engine* direct = nullptr;
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        direct = reg().audio_engine;
    }
    if (direct != nullptr) {
        const audio::ParamId pid = direct->find_parameter(name);
        if (pid == audio::kNoParameter) return false;
        *out = direct->parameter(pid);
        return true;
    }
    const JageApi& api = scripting::api();
    if (api.audio_parameter_get == nullptr) return false;
    const double v = api.audio_parameter_get(name.data(), static_cast<std::uint32_t>(name.size()), JAGE_AUDIO_PARAM_VALUE);
    if (v != v) return false;
    *out = static_cast<float>(v);
    return true;
}

struct PresentInit {
    PresentInit() {
        PresentWriters w;
        w.write_property_block = &write_property_block;
        w.read_property_block = &read_property_block;
        w.write_material = &write_material;
        w.read_material = &read_material;
        w.write_audio_bus = &write_audio_bus;
        w.read_audio_bus = &read_audio_bus;
        w.write_audio_param = &write_audio_param;
        w.read_audio_param = &read_audio_param;
        register_present_writers(w);
    }
};
const PresentInit g_present_init;

}  // namespace

void bind_property_block(std::uint64_t id, renderer::PropertyBlock* block) {
    std::lock_guard<std::mutex> lock(reg().mu);
    if (block == nullptr) reg().blocks.erase(id);
    else reg().blocks[id] = block;
}

void unbind_property_block(Stage& stage, std::uint64_t id) {
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        reg().blocks.erase(id);
    }
    (void)stage.kill_target(Writer::PropertyBlock, id);
}

void bind_material(std::uint64_t id, renderer::RuntimeMaterial* material) {
    std::lock_guard<std::mutex> lock(reg().mu);
    if (material == nullptr) reg().materials.erase(id);
    else reg().materials[id] = material;
}

void unbind_material(Stage& stage, std::uint64_t id) {
    {
        std::lock_guard<std::mutex> lock(reg().mu);
        reg().materials.erase(id);
    }
    (void)stage.kill_target(Writer::RuntimeMaterial, id);
}

void bind_audio(audio::Engine* engine) {
    std::lock_guard<std::mutex> lock(reg().mu);
    reg().audio_engine = engine;
}

}  // namespace jage::tween::present
