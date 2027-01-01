// The icon's PNG files as pixels: the platform layer links no image library, and _NET_WM_ICON takes raw ones.
#include <array>
#include <cstdlib>
#include <cstring>
#include <string>

#include "jage/platform/app_icon.hpp"
#include "jage/platform/file.hpp"
#include "window_system.hpp"

namespace jage::platform::linux_desktop {
namespace {

// RFC 1951, read a bit at a time: an icon is a few kilobytes and is read once.
class Inflater {
public:
    Inflater(std::span<const std::uint8_t> in, std::size_t expected) : in_(in), expected_(expected) { out_.reserve(expected); }
    [[nodiscard]] bool run() {
        for (bool last = false; !last;) {
            last = bits(1) != 0;
            const unsigned type = bits(2);
            if (type == 0 ? !stored() : type == 1 ? !fixed() : type == 2 ? !dynamic() : true) return false;
            if (failed_) return false;
        }
        return out_.size() == expected_;
    }
    [[nodiscard]] std::vector<std::uint8_t>& out() noexcept { return out_; }

private:
    struct Codes {
        std::array<std::uint16_t, 16> count{};
        std::array<std::uint16_t, 320> symbol{};
    };
    unsigned bits(unsigned n) {
        unsigned v = 0;
        for (unsigned i = 0; i < n; ++i, ++at_) {
            if (at_ / 8 >= in_.size()) { failed_ = true; return 0; }
            v |= ((in_[at_ / 8] >> (at_ % 8)) & 1u) << i;
        }
        return v;
    }
    static void build(Codes& c, std::span<const std::uint8_t> lengths) {
        c.count.fill(0);
        for (const std::uint8_t l : lengths) ++c.count[l];
        c.count[0] = 0;
        std::array<std::uint16_t, 16> offset{};
        for (std::size_t i = 1; i < 15; ++i) offset[i + 1] = static_cast<std::uint16_t>(offset[i] + c.count[i]);
        for (std::size_t s = 0; s < lengths.size(); ++s)
            if (lengths[s] != 0) c.symbol[offset[lengths[s]]++] = static_cast<std::uint16_t>(s);
    }
    int decode(const Codes& c) {
        int code = 0, first = 0, index = 0;
        for (std::size_t length = 1; length < 16; ++length) {
            code |= static_cast<int>(bits(1));
            if (failed_) return -1;
            const int count = c.count[length];
            if (code - count < first) return c.symbol[static_cast<std::size_t>(index + (code - first))];
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        return -1;
    }
    bool stored() {
        at_ = (at_ + 7) / 8 * 8;
        const unsigned length = bits(16);
        if ((length ^ 0xFFFFu) != bits(16) || failed_ || at_ / 8 + length > in_.size() || out_.size() + length > expected_) return false;
        out_.insert(out_.end(), in_.begin() + static_cast<std::ptrdiff_t>(at_ / 8), in_.begin() + static_cast<std::ptrdiff_t>(at_ / 8 + length));
        at_ += std::size_t{length} * 8;
        return true;
    }
    bool fixed() {
        std::array<std::uint8_t, 288> lengths{};
        for (std::size_t i = 0; i < lengths.size(); ++i) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        std::array<std::uint8_t, 30> distances{};
        distances.fill(5);
        Codes l, d;
        build(l, lengths);
        build(d, distances);
        return codes(l, d);
    }
    bool dynamic() {
        constexpr std::array<std::uint8_t, 19> kOrder = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        const std::size_t literals = bits(5) + 257, distances = bits(5) + 1, used = bits(4) + 4;
        if (failed_ || literals > 286 || distances > 30) return false;
        std::array<std::uint8_t, 320> lengths{};
        for (std::size_t i = 0; i < used; ++i) lengths[kOrder[i]] = static_cast<std::uint8_t>(bits(3));
        Codes order;
        build(order, std::span<const std::uint8_t>(lengths).first(19));
        lengths.fill(0);
        for (std::size_t i = 0; i < literals + distances;) {
            const int symbol = decode(order);
            if (symbol < 0) return false;
            if (symbol < 16) { lengths[i++] = static_cast<std::uint8_t>(symbol); continue; }
            if (symbol == 16 && i == 0) return false;
            const std::uint8_t value = symbol == 16 ? lengths[i - 1] : std::uint8_t{0};
            std::size_t repeat = symbol == 16 ? 3 + bits(2) : symbol == 17 ? 3 + bits(3) : 11 + bits(7);
            if (failed_ || i + repeat > literals + distances) return false;
            while (repeat-- != 0) lengths[i++] = value;
        }
        Codes l, d;
        build(l, std::span<const std::uint8_t>(lengths).first(literals));
        build(d, std::span<const std::uint8_t>(lengths).subspan(literals, distances));
        return codes(l, d);
    }
    bool codes(const Codes& l, const Codes& d) {
        constexpr std::array<std::uint16_t, 29> kLength = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        constexpr std::array<std::uint8_t, 29> kLengthBits = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        constexpr std::array<std::uint16_t, 30> kDistance = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        constexpr std::array<std::uint8_t, 30> kDistanceBits = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
        for (;;) {
            const int symbol = decode(l);
            if (symbol < 0 || symbol > 285) return false;
            if (symbol == 256) return true;
            if (symbol < 256) {
                if (out_.size() == expected_) return false;
                out_.push_back(static_cast<std::uint8_t>(symbol));
                continue;
            }
            const auto li = static_cast<std::size_t>(symbol - 257);
            std::size_t length = kLength[li] + bits(kLengthBits[li]);
            const int ds = decode(d);
            if (ds < 0 || ds > 29) return false;
            const std::size_t distance = kDistance[static_cast<std::size_t>(ds)] + bits(kDistanceBits[static_cast<std::size_t>(ds)]);
            if (failed_ || distance > out_.size() || out_.size() + length > expected_) return false;
            while (length-- != 0) out_.push_back(out_[out_.size() - distance]);
        }
    }

    std::span<const std::uint8_t> in_;
    std::size_t expected_, at_ = 0;  // at_ counts bits
    std::vector<std::uint8_t> out_;
    bool failed_ = false;
};

std::uint32_t big_endian(std::span<const std::uint8_t> b, std::size_t at) noexcept {
    return static_cast<std::uint32_t>(b[at]) << 24 | static_cast<std::uint32_t>(b[at + 1]) << 16 | static_cast<std::uint32_t>(b[at + 2]) << 8 | b[at + 3];
}

}  // namespace

bool decode_icon_png(std::span<const std::uint8_t> png, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    constexpr std::uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (png.size() < 33 || std::memcmp(png.data(), kSignature, sizeof kSignature) != 0) return false;
    width = big_endian(png, 16);
    height = big_endian(png, 20);
    if (width == 0 || height == 0 || width > 1024 || height > 1024 || png[24] != 8 || png[25] != 6 || png[28] != 0) return false;
    std::vector<std::uint8_t> packed;
    for (std::size_t at = 8; at + 12 <= png.size();) {
        const std::size_t length = big_endian(png, at);
        if (length > png.size() - at - 12) return false;
        if (std::memcmp(png.data() + at + 4, "IDAT", 4) == 0) packed.insert(packed.end(), png.begin() + static_cast<std::ptrdiff_t>(at + 8), png.begin() + static_cast<std::ptrdiff_t>(at + 8 + length));
        at += length + 12;
    }
    if (packed.size() < 6) return false;
    const std::size_t stride = std::size_t{width} * 4;
    Inflater inflater(std::span<const std::uint8_t>(packed).subspan(2), (stride + 1) * height);
    if (!inflater.run()) return false;
    const std::vector<std::uint8_t>& rows = inflater.out();
    rgba.assign(stride * height, 0);
    for (std::size_t y = 0; y < height; ++y) {
        const std::uint8_t filter = rows[y * (stride + 1)];
        const std::uint8_t* in = rows.data() + y * (stride + 1) + 1;
        std::uint8_t* out = rgba.data() + y * stride;
        const std::uint8_t* above = y == 0 ? nullptr : out - stride;
        if (filter > 4) return false;
        for (std::size_t x = 0; x < stride; ++x) {
            const int a = x >= 4 ? out[x - 4] : 0, b = above != nullptr ? above[x] : 0, c = above != nullptr && x >= 4 ? above[x - 4] : 0;
            int guess = 0;
            if (filter == 1) guess = a;
            else if (filter == 2) guess = b;
            else if (filter == 3) guess = (a + b) / 2;
            else if (filter == 4) {
                const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
                guess = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
            }
            out[x] = static_cast<std::uint8_t>(in[x] + guess);
        }
    }
    return true;
}

std::vector<std::vector<std::uint8_t>> window_icon_pngs(std::string_view folder, std::uint32_t largest) {
    std::vector<std::vector<std::uint8_t>> own, engine;
    for (const AppIconImage& image : app_icon_images()) {
        if (image.size > largest) continue;
        engine.emplace_back(image.png.begin(), image.png.end());
        const std::string size = std::to_string(image.size), apps = join(folder, "icons/hicolor/" + size + "x" + size + "/apps");
        std::vector<FileInfo> entries;
        if (!is_directory(apps) || !list_directory(apps, entries)) continue;
        for (const FileInfo& e : entries)
            if (std::vector<std::uint8_t> png; e.name.ends_with(".png") && read_file(join(apps, e.name), png)) { own.push_back(std::move(png)); break; }
    }
    return own.empty() ? engine : own;
}

}  // namespace jage::platform::linux_desktop
