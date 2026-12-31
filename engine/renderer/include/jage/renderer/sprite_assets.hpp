#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/renderer.hpp"

// A sprite's page as the binders read it (manual 46, "Builds, release and streaming"): an atlas's layers or a loose sprite's texture,
// read on any thread, then uploaded and bound on the frame thread with every sprite of the page.
namespace jage::renderer {

struct PreparedSpritePage {
    std::uint64_t page = 0;                     // the atlas id, or the texture id of a loose sprite
    std::string texture_key;                    // the page texture's store key
    bool array = false;                         // an atlas: its layers as one 2D array texture
    std::vector<assets::TextureBlob> layers;    // an atlas's layers, or a loose sprite's derivation
    assets::Image image;                        // a loose sprite without a derivation (a profile without block formats)
    assets::SamplerSettings sampler;
    std::vector<std::pair<std::uint64_t, SpriteBinding>> sprites;  // ascending id, a Single texture's own id beside its sprite
    std::uint64_t bytes = 0;                    // the texels it uploads
};

// The page an id draws from without reading texels: a sprite's, an atlas id's own, a Single texture's; 0 when it names none.
[[nodiscard]] std::uint64_t sprite_page_of(assets::Database& db, std::uint64_t id);
// A built client's from its sprite table, a project's derived now with `profile`; false with `error` naming the sprite or atlas.
[[nodiscard]] bool prepare_sprite_page(assets::Database& db, std::uint64_t id, std::string_view profile, PreparedSpritePage& out, std::string& error);
// The frame thread: the page's texture uploaded once and every sprite of it bound; the requested `id` (the page's own id: all of
// them) for `owner`, the rest for the scenes. A page bound with other content takes the new texture and rects, owners kept.
[[nodiscard]] bool upload_sprite_page(Renderer& renderer, const PreparedSpritePage& page, Renderer::AssetOwner owner, std::uint64_t id, std::string& error);
// A bound page read again (a re-packed atlas, a changed sprite texture) and swapped in when its content changed; true when unbound.
[[nodiscard]] bool refresh_sprite_page(Renderer& renderer, assets::Database& db, std::uint64_t id, std::string& error, std::string_view profile = {});
// The profile sprites bind with: a built client's sprite table's, else the texture bind profile.
[[nodiscard]] std::string sprite_bind_profile(assets::Database& db);

}  // namespace jage::renderer
