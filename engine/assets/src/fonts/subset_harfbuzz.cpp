#include "jage/assets/font_subset.hpp"

#include <cstring>
#include <limits>

#include <hb-subset.h>

namespace jage::assets {
namespace {

struct BlobGuard {
    hb_blob_t* ptr = nullptr;
    ~BlobGuard() { if (ptr != nullptr) hb_blob_destroy(ptr); }
};
struct FaceGuard {
    hb_face_t* ptr = nullptr;
    ~FaceGuard() { if (ptr != nullptr) hb_face_destroy(ptr); }
};
struct InputGuard {
    hb_subset_input_t* ptr = nullptr;
    ~InputGuard() { if (ptr != nullptr) hb_subset_input_destroy(ptr); }
};

}  // namespace

bool font_subsetter_available() noexcept { return true; }

std::string_view font_subsetter_version() noexcept { return "harfbuzz-" JAGE_HARFBUZZ_VERSION_TEXT; }

bool subset_font(std::span<const std::uint8_t> bytes, std::span<const std::uint32_t> glyphs, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    if (bytes.empty() || bytes.size() > static_cast<std::size_t>(std::numeric_limits<unsigned int>::max())) {
        error = "font subset input is empty or too large";
        return false;
    }
    if (glyphs.empty()) {
        error = "font subset glyph list is empty";
        return false;
    }
    BlobGuard src{hb_blob_create(reinterpret_cast<const char*>(bytes.data()), static_cast<unsigned int>(bytes.size()),
                                 HB_MEMORY_MODE_READONLY, nullptr, nullptr)};
    if (src.ptr == nullptr) {
        error = "failed to create font blob";
        return false;
    }
    FaceGuard face{hb_face_create(src.ptr, 0)};
    if (face.ptr == nullptr || hb_face_get_glyph_count(face.ptr) == 0) {
        error = "input is not a valid OpenType or TrueType font";
        return false;
    }
    InputGuard input{hb_subset_input_create_or_fail()};
    if (input.ptr == nullptr) {
        error = "failed to allocate subset input";
        return false;
    }
    hb_set_t* unicodes = hb_subset_input_unicode_set(input.ptr);
    for (const std::uint32_t cp : glyphs) hb_set_add(unicodes, static_cast<hb_codepoint_t>(cp));
    // retain all OpenType layout features (kerning, ligatures, mark positioning, localized forms)
    hb_set_t* features = hb_subset_input_set(input.ptr, HB_SUBSET_SETS_LAYOUT_FEATURE_TAG);
    hb_set_clear(features);
    hb_set_invert(features);
    FaceGuard subset{hb_subset_or_fail(face.ptr, input.ptr)};
    if (subset.ptr == nullptr) {
        error = "HarfBuzz subsetter failed";
        return false;
    }
    BlobGuard result{hb_face_reference_blob(subset.ptr)};
    unsigned int len = 0;
    const char* data = result.ptr != nullptr ? hb_blob_get_data(result.ptr, &len) : nullptr;
    if (data == nullptr || len == 0) {
        error = "HarfBuzz produced an empty subset";
        return false;
    }
    out.resize(len);
    std::memcpy(out.data(), data, len);
    return true;
}

}  // namespace jage::assets
