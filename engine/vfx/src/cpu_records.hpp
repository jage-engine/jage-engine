#pragma once

#include "jage/vfx/vfx.hpp"

namespace jage::vfx {

class CpuRecords {
public:
    void build(const Modules& m, const ParticleState& state, const ParticleData& data, const scene::Mat4& to_world, float scale,
               ParticleSort mode, const schema::Vec3& eye, const schema::Vec3& forward, std::vector<ExpandRecord>& records);
    [[nodiscard]] std::size_t sort_keys() const noexcept { return keys_.size(); }

private:
    struct Key { float value; std::uint32_t index; };
    std::vector<Key> keys_;
    std::vector<ParticleLook> looks_;
};

}  // namespace jage::vfx
