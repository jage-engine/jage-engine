#pragma once
#include <algorithm>
#include <initializer_list>
#include <map>

#include "jage/core/command_part.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/vfx/preview.hpp"

namespace jage::vfx::cli {
struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::string> opts;
    [[nodiscard]] bool has(const std::string& k) const { return opts.contains(k); }
    [[nodiscard]] std::string get(const std::string& k, std::string fallback = {}) const { const auto it = opts.find(k); return it == opts.end() ? fallback : it->second; }
    // the first option given that is not one of `known`, "--name"; empty when every option is read
    [[nodiscard]] std::string unknown(std::initializer_list<std::string_view> known) const {
        for (const auto& option : opts) if (std::find(known.begin(), known.end(), option.first) == known.end()) return "--" + option.first;
        return {};
    }
};

Args parse(std::span<const std::string_view> args, std::size_t first);
std::unique_ptr<rhi::Device> device(const char* name);
void print(const core::json::Value& v);
bool preview(renderer::Renderer& target, ecs::World& world, std::string& error);
std::uint64_t particle_material(renderer::Renderer& rn, std::string_view key, renderer::BlendMode blend, bool soft, std::string_view texture);
ecs::Entity place(ecs::World& w, const ParticleAsset& asset, const schema::Vec3& at, float scale, std::uint64_t material);
rhi::Format scene_target_format(const rhi::Device& dev) noexcept;
int measure(const Args& a, bool (*stage)(ecs::World&) = nullptr);

}  // namespace jage::vfx::cli
