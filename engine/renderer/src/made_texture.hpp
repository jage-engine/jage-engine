#pragma once
// source: own, manual 15 "Loaded textures"
#include <cstdint>
#include <utility>

#include "jage/renderer/gpu.hpp"

namespace jage::renderer {

// A texture a loader thread made; one nobody took over goes back, on whatever thread.
class MadeTexture {
public:
    MadeTexture() = default;
    MadeTexture(const TextureStore& store, TextureStore::LoadedTexture&& t) : store_(&store), t_(std::move(t)) {}
    ~MadeTexture() { give_up(); }
    MadeTexture(MadeTexture&& o) noexcept : store_(o.store_), t_(std::exchange(o.t_, {})) {}
    MadeTexture& operator=(MadeTexture&& o) noexcept {
        if (this == &o) return *this;
        give_up();
        store_ = o.store_;
        t_ = std::exchange(o.t_, {});
        return *this;
    }
    MadeTexture(const MadeTexture&) = delete;
    MadeTexture& operator=(const MadeTexture&) = delete;
    void give_up() { if (t_.valid()) store_->give_up(std::move(t_)); }
    [[nodiscard]] bool valid() const noexcept { return t_.valid(); }
    [[nodiscard]] std::uint64_t bytes() const noexcept { return t_.kept_bytes; }
    [[nodiscard]] const LoadUploads::Ticket& ticket() const noexcept JAGE_LIFETIMEBOUND { return t_.ticket; }
    [[nodiscard]] const TextureStore::LoadedTexture& texture() const noexcept JAGE_LIFETIMEBOUND { return t_; }
    [[nodiscard]] TextureStore::LoadedTexture&& take() noexcept JAGE_LIFETIMEBOUND { return std::move(t_); }

private:
    const TextureStore* store_ = nullptr;
    TextureStore::LoadedTexture t_;
};

}  // namespace jage::renderer
