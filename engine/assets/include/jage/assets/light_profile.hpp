#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// IES photometric files (manual 15, "IES profiles"): the reader of IESNA LM-63 type C data and the table a light samples. Every bit
// is decided by + - * /, comparisons and core::detmath, so two machines derive the same table.
namespace jage::assets {

// The table's rows: a quarter degree from 0 (along the light's aim) to 180, so every angle a file states in quarter degrees is a row.
inline constexpr std::uint32_t kLightProfileRows = 721;
// Its columns when the distribution changes around the aim: a degree from 0 to 360, the last the first again. One column otherwise.
inline constexpr std::uint32_t kLightProfileColumns = 361;
// What a file may state: angles per axis, bytes and candela after its multipliers.
inline constexpr std::uint32_t kLightProfileMaxAngles = 4096;
inline constexpr std::size_t kLightProfileMaxBytes = 16u << 20;
inline constexpr double kLightProfileMaxCandela = 1e12;

struct LightProfile {
    std::uint32_t columns = 1, rows = kLightProfileRows;
    std::vector<float> shape;      // columns x rows, row by row: the intensity over the file's peak, 0 to 1
    double peak_candela = 0;       // the file's largest intensity with its multipliers
    double integral = 0;           // the shape over the sphere in steradian: 4 pi where it is 1 everywhere
    double lumens = 0;             // peak_candela x integral: the flux of the distribution
    std::uint32_t vertical_angles = 0, horizontal_angles = 0;  // as the file states them
};

// Reads the text of an .ies file. False with `error` as "<file>:<line>: <reason>"; `file` is only the name the message carries.
[[nodiscard]] bool parse_light_profile(std::string_view text, std::string_view file, LightProfile& out, std::string& error);
// The shape at an angle from the aim and an angle around it in degrees, as the shaders read the table (linear between its texels).
[[nodiscard]] double light_profile_at(const LightProfile& profile, double vertical_degrees, double horizontal_degrees) noexcept;
// The text of a type C file in the 2002 form from angles in degrees and candela by horizontal angle then vertical angle.
[[nodiscard]] std::string light_profile_text(const std::vector<double>& vertical, const std::vector<double>& horizontal, const std::vector<double>& candela);

// A path that ends in .ies, whatever its case.
[[nodiscard]] inline bool is_light_profile_path(std::string_view path) noexcept {
    if (path.size() < 4 || path[path.size() - 4] != '.') return false;
    const auto low = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    return low(path[path.size() - 3]) == 'i' && low(path[path.size() - 2]) == 'e' && low(path[path.size() - 1]) == 's';
}

void register_light_profile_importer();

}  // namespace jage::assets

JAGE_FP_STRICT_END
