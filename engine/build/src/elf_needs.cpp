#include "elf_needs.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <string_view>

namespace jage::build::detail {
namespace {

class Image {
public:
    explicit Image(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}
    template <typename T>
    [[nodiscard]] T at(std::uint64_t offset) const {
        T v{};
        if (offset <= bytes_.size() && bytes_.size() - offset >= sizeof(T)) std::memcpy(&v, bytes_.data() + offset, sizeof(T));
        return v;
    }
    [[nodiscard]] std::string_view text(std::uint64_t offset) const {
        if (offset >= bytes_.size()) return {};
        const auto* start = reinterpret_cast<const char*>(bytes_.data() + offset);
        return std::string_view(start, ::strnlen(start, static_cast<std::size_t>(bytes_.size() - offset)));
    }

private:
    std::span<const std::uint8_t> bytes_;
};

}  // namespace

bool read_elf_needs(std::span<const std::uint8_t> bytes, ElfNeeds& out) {
    out = {};
    constexpr std::uint8_t kMagic[6] = {0x7F, 'E', 'L', 'F', 2, 1};  // 64 bits, little endian
    if (bytes.size() < 64 || std::memcmp(bytes.data(), kMagic, sizeof kMagic) != 0) return false;
    const Image image(bytes);
    const auto sections = image.at<std::uint64_t>(40);
    const auto size = image.at<std::uint16_t>(58), count = image.at<std::uint16_t>(60);
    constexpr std::uint32_t kDynamic = 6, kVersionNeeds = 0x6FFFFFFE;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint64_t header = sections + std::uint64_t{i} * size;
        const auto type = image.at<std::uint32_t>(header + 4);
        if (type != kDynamic && type != kVersionNeeds) continue;
        const auto offset = image.at<std::uint64_t>(header + 24), length = image.at<std::uint64_t>(header + 32);
        const std::uint64_t strings = image.at<std::uint64_t>(sections + std::uint64_t{image.at<std::uint32_t>(header + 40)} * size + 24);
        if (offset > bytes.size() || length > bytes.size() - offset) return false;
        if (type == kDynamic) {
            for (std::uint64_t at = offset; at + 16 <= offset + length; at += 16)
                if (image.at<std::uint64_t>(at) == 1) out.libraries.emplace_back(image.text(strings + image.at<std::uint64_t>(at + 8)));
            continue;
        }
        std::uint64_t need = offset;
        for (auto needs = image.at<std::uint32_t>(header + 44); needs != 0; --needs) {
            std::uint64_t version = need + image.at<std::uint32_t>(need + 8);
            for (auto versions = image.at<std::uint16_t>(need + 2); versions != 0; --versions) {
                const std::string_view name = image.text(strings + image.at<std::uint32_t>(version + 8));
                constexpr std::string_view kGlibc = "GLIBC_2.";
                std::uint32_t minor = 0;
                if (name.starts_with(kGlibc) && std::from_chars(name.data() + kGlibc.size(), name.data() + name.size(), minor).ec == std::errc{}) out.glibc = std::max(out.glibc, 2000 + minor);
                const auto next = image.at<std::uint32_t>(version + 12);
                if (next == 0) break;
                version += next;
            }
            const auto next = image.at<std::uint32_t>(need + 12);
            if (next == 0) break;
            need += next;
        }
    }
    return true;
}

std::string glibc_text(std::uint32_t version) { return std::to_string(version / 1000) + "." + std::to_string(version % 1000); }

}  // namespace jage::build::detail
