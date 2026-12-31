// IES photometric files (manual 15, "IES profiles"): the reader, the table a light samples and what the reader refuses.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/light_profile.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;

namespace {
constexpr double kPi = 3.14159265358979323846;

// A downlight of 1000 cd along its aim that falls in a line to 0 at 90 degrees, in steps of ten.
std::string ramp() {
    std::vector<double> vertical, candela;
    for (int i = 0; i <= 9; ++i) { vertical.push_back(10.0 * i); candela.push_back(1000.0 * (1.0 - i / 9.0)); }
    return a::light_profile_text(vertical, {0.0}, candela);
}

bool refused(const std::string& text, const char* names, std::uint32_t line = 0) {
    a::LightProfile p;
    std::string error;
    const bool ok = a::parse_light_profile(text, "lamps/test.ies", p, error);
    const std::string at = line != 0 ? "lamps/test.ies:" + std::to_string(line) + ":" : std::string("lamps/test.ies:");
    const bool named = !ok && error.find(at) == 0 && error.find(names) != std::string::npos;
    if (!named) std::printf("    expected a refusal at \"%s\" naming \"%s\", got %s \"%s\"\n", at.c_str(), names, ok ? "a profile and" : "the refusal", error.c_str());
    return named;
}

std::string replaced(std::string text, const std::string& from, const std::string& to) {
    const std::size_t at = text.find(from);
    if (at != std::string::npos) text.replace(at, from.size(), to);
    return text;
}
}  // namespace

JAGE_TEST(light_profile, a_ramp_reads_as_its_shape_with_its_peak_and_flux) {
    a::LightProfile p;
    std::string error;
    JAGE_CHECK(a::parse_light_profile(ramp(), "ramp.ies", p, error));
    JAGE_CHECK(p.columns == 1 && p.rows == a::kLightProfileRows && p.shape.size() == a::kLightProfileRows && p.vertical_angles == 10 && p.horizontal_angles == 1);
    JAGE_CHECK(p.peak_candela == 1000.0);
    bool ok = true;
    for (const double degrees : {0.0, 10.0, 25.0, 45.0, 89.75, 90.0, 120.0, 180.0}) {
        const double want = degrees < 90.0 ? 1.0 - degrees / 90.0 : 0.0, got = a::light_profile_at(p, degrees, 0.0);
        if (std::abs(got - want) > 1e-6) { std::printf("    %.2f degrees: %.8f, the file holds %.8f\n", degrees, got, want); ok = false; }
    }
    JAGE_CHECK(ok);
    // the integral of (1 - 2 t / pi) sin t over the lower half is 2 pi (1 - 2 / pi)
    const double want = 2.0 * kPi * (1.0 - 2.0 / kPi);
    std::printf("    integral %.6f sr, the closed form %.6f; %.2f lm\n", p.integral, want, p.lumens);
    JAGE_CHECK(std::abs(p.integral - want) < 1e-4 * want && std::abs(p.lumens - 1000.0 * p.integral) < 1e-9 * p.lumens);
}

JAGE_TEST(light_profile, the_same_intensity_everywhere_is_four_pi_and_two_readings_are_the_same_bits) {
    const std::string text = a::light_profile_text({0.0, 90.0, 180.0}, {0.0}, {250.0, 250.0, 250.0});
    a::LightProfile p, again;
    std::string error;
    JAGE_CHECK(a::parse_light_profile(text, "ball.ies", p, error) && a::parse_light_profile(text, "elsewhere/ball.ies", again, error));
    JAGE_CHECK(std::abs(p.integral - 4.0 * kPi) < 1e-9 && p.peak_candela == 250.0 && a::light_profile_at(p, 137.3, 211.0) == 1.0);
    JAGE_CHECK(p.shape == again.shape && p.integral == again.integral);
}

JAGE_TEST(light_profile, the_multipliers_scale_the_candela_and_the_older_forms_read) {
    // the 1995 form with a tilt table inside the file, commas between numbers and the values over several lines
    const std::string text = "IESNA:LM-63-1995\n[TEST] 1\nTILT=INCLUDE\n1\n2\n0 90\n1.0 0.8\n1, 1000, 2.0, 3, 1, 1, 1, 0.1, 0.1, 0\n0.5 1.0 40\n0, 45,\n90\n0\n100\n50 0\n";
    a::LightProfile p;
    std::string error;
    JAGE_CHECK(a::parse_light_profile(text, "old.ies", p, error));
    JAGE_CHECK(p.peak_candela == 100.0 && std::abs(a::light_profile_at(p, 45.0, 0.0) - 0.5) < 1e-6 && a::light_profile_at(p, 22.5, 0.0) > 0.74 && a::light_profile_at(p, 22.5, 0.0) < 0.76);
    // the 1986 form: no line names the standard
    JAGE_CHECK(a::parse_light_profile("a lamp\nTILT=NONE\n1 -1 1 2 1 1 2 0 0 0\n1 1 0\n0 90\n0\n10 5\n", "first.ies", p, error) && p.peak_candela == 10.0);
    // an uplight states 90 to 180: nothing below the horizon
    JAGE_CHECK(a::parse_light_profile(a::light_profile_text({90.0, 180.0}, {0.0}, {40.0, 80.0}), "up.ies", p, error));
    JAGE_CHECK(a::light_profile_at(p, 60.0, 0.0) == 0.0 && a::light_profile_at(p, 180.0, 0.0) == 1.0 && std::abs(a::light_profile_at(p, 135.0, 0.0) - 0.75) < 1e-6);
}

JAGE_TEST(light_profile, the_planes_of_symmetry_fill_the_circle) {
    const std::vector<double> vertical = {0.0, 90.0};
    a::LightProfile p;
    std::string error;
    // a quadrant: 100 cd along 0, 20 along 90 at the horizon
    JAGE_CHECK(a::parse_light_profile(a::light_profile_text(vertical, {0.0, 90.0}, {100.0, 100.0, 100.0, 20.0}), "quarter.ies", p, error) && p.columns == a::kLightProfileColumns);
    JAGE_CHECK(a::light_profile_at(p, 90.0, 0.0) == 1.0 && std::abs(a::light_profile_at(p, 90.0, 90.0) - 0.2) < 1e-6 && a::light_profile_at(p, 90.0, 180.0) == 1.0 && std::abs(a::light_profile_at(p, 90.0, 270.0) - 0.2) < 1e-6);
    JAGE_CHECK(std::abs(a::light_profile_at(p, 90.0, 45.0) - 0.6) < 1e-6 && std::abs(a::light_profile_at(p, 90.0, 135.0) - 0.6) < 1e-6 && a::light_profile_at(p, 90.0, 360.0) == 1.0);
    // a half: 0 to 180, mirrored into the other half
    JAGE_CHECK(a::parse_light_profile(a::light_profile_text(vertical, {0.0, 90.0, 180.0}, {100.0, 100.0, 100.0, 50.0, 100.0, 10.0}), "half.ies", p, error));
    JAGE_CHECK(std::abs(a::light_profile_at(p, 90.0, 270.0) - 0.5) < 1e-6 && std::abs(a::light_profile_at(p, 90.0, 180.0) - 0.1) < 1e-6 && a::light_profile_at(p, 90.0, 0.0) == 1.0);
    // the whole circle as stated, and 90 to 270 mirrored across that plane
    JAGE_CHECK(a::parse_light_profile(a::light_profile_text(vertical, {0.0, 90.0, 180.0, 270.0, 360.0}, {80.0, 80.0, 80.0, 40.0, 80.0, 20.0, 80.0, 60.0, 80.0, 80.0}), "whole.ies", p, error));
    JAGE_CHECK(a::light_profile_at(p, 90.0, 0.0) == 1.0 && std::abs(a::light_profile_at(p, 90.0, 90.0) - 0.5) < 1e-6 && std::abs(a::light_profile_at(p, 90.0, 180.0) - 0.25) < 1e-6 && std::abs(a::light_profile_at(p, 90.0, 270.0) - 0.75) < 1e-6);
    JAGE_CHECK(a::parse_light_profile(a::light_profile_text(vertical, {90.0, 180.0, 270.0}, {100.0, 100.0, 100.0, 30.0, 100.0, 60.0}), "side.ies", p, error));
    JAGE_CHECK(a::light_profile_at(p, 90.0, 90.0) == 1.0 && std::abs(a::light_profile_at(p, 90.0, 0.0) - 0.3) < 1e-6 && std::abs(a::light_profile_at(p, 90.0, 270.0) - 0.6) < 1e-6 && std::abs(a::light_profile_at(p, 90.0, 315.0) - 0.45) < 1e-6);
}

JAGE_TEST(light_profile, foreign_input_is_refused_by_file_and_line) {
    const std::string good = ramp();
    a::LightProfile p;
    std::string error;
    JAGE_CHECK(a::parse_light_profile(good, "lamps/test.ies", p, error));
    JAGE_CHECK(refused("", "ends before its TILT= line", 1));
    JAGE_CHECK(refused("IESNA:LM-63-2002\n[TEST] x\n", "ends before its TILT= line", 3));
    JAGE_CHECK(refused(std::string("IESNA\0TILT=NONE\n", 16), "zero byte", 1));
    JAGE_CHECK(refused(replaced(good, "TILT=NONE", "TILT=lamp.tlt"), "a tilt file is not", 4));
    // counts: none, a fraction, more than the reader takes, and more values promised than the file holds
    JAGE_CHECK(refused(replaced(good, "1 -1 1 10 1 1 2", "1 -1 1 0 1 1 2"), "the number of vertical angles must be a whole number from 1 to 4096", 5));
    JAGE_CHECK(refused(replaced(good, "1 -1 1 10 1 1 2", "1 -1 1 10.5 1 1 2"), "the number of vertical angles must be a whole number", 5));
    JAGE_CHECK(refused(replaced(good, "1 -1 1 10 1 1 2", "1 -1 1 10 4000000000 1 2"), "the number of horizontal angles must be a whole number from 1 to 4096", 5));
    JAGE_CHECK(refused(replaced(good, "1 -1 1 10 1 1 2", "1 -1 1 12 1 1 2"), "the vertical angles do not rise", 8));
    JAGE_CHECK(refused(a::light_profile_text({0.0, 90.0}, {0.0}, {5.0}), "the file ends where a candela value is expected"));
    JAGE_CHECK(refused(good.substr(0, good.size() / 2), "the file ends where"));
    // numbers: a word, not a number, past a double's range, below zero
    JAGE_CHECK(refused(replaced(good, "1000.000000", "bright"), "a candela value is no number: \"bright\"", 9));
    JAGE_CHECK(refused(replaced(good, "1000.000000", "nan"), "a candela value is no number", 9));
    JAGE_CHECK(refused(replaced(good, "1000.000000", "inf"), "a candela value is no number", 9));
    JAGE_CHECK(refused(replaced(good, "1000.000000", "1e999"), "a candela value is not a finite number", 9));
    JAGE_CHECK(refused(replaced(good, "1000.000000", "1e300"), "above 1e12", 9));
    JAGE_CHECK(refused(replaced(good, "1000.000000", "-5"), "a candela value is negative", 9));
    JAGE_CHECK(refused(replaced(good, "1 -1 1 10", "1 -1 1e400 10"), "the candela multiplier is not a finite number", 5));
    JAGE_CHECK(refused(replaced(good, "1 -1 1 10", "1 -1 0 10"), "the candela multiplier must be above 0", 5));
    JAGE_CHECK(refused(replaced(good, "1 1 0\n", "0 1 0\n"), "the ballast factors", 6));
    // angles: out of range, falling, a span no symmetry explains, and the other photometric types
    JAGE_CHECK(refused(replaced(good, "20.000000 30.000000", "20.000000 15.000000"), "the vertical angles do not rise", 7));
    JAGE_CHECK(refused(replaced(good, "90.000000\n", "95.000000\n"), "must start at 0 or 90 and end at 90 or 180", 7));
    JAGE_CHECK(refused(replaced(good, "90.000000\n", "200.000000\n"), "a vertical angle is outside 0 to 180", 7));
    JAGE_CHECK(refused(a::light_profile_text({0.0, 90.0}, {0.0, 120.0}, {1.0, 1.0, 1.0, 1.0}), "the horizontal angles must span", 8));
    JAGE_CHECK(refused(a::light_profile_text({0.0, 90.0}, {30.0}, {1.0, 1.0}), "a single horizontal angle must be 0", 8));
    JAGE_CHECK(refused(replaced(good, "10 1 1 2", "10 1 2 2"), "the photometric type is B", 5));
    JAGE_CHECK(refused(a::light_profile_text({0.0, 90.0}, {0.0}, {0.0, 0.0}), "every candela value is 0"));
    JAGE_CHECK(refused(std::string(64, '\x07') + "\nTILT=NONE\n\xff\xfe\x01\n", "the number of lamps is no number", 3));
}

JAGE_TEST(light_profile, the_importer_takes_ies_files_and_names_a_broken_one) {
    jage::jobs::start();
    const jage::test::TempDir tmp("light-profile-import", false);
    const std::string assets = jage::platform::join(tmp.path(), "assets");
    (void)jage::platform::create_directories(jage::platform::join(assets, "lamps"));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "lamps/ramp.ies"), ramp()));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "lamps/cut.ies"), ramp().substr(0, 80)));
    a::Database db(tmp.path());
    JAGE_CHECK(db.open());
    db.scan();
    const auto good = db.find_path("lamps/ramp.ies"), cut = db.find_path("lamps/cut.ies");
    JAGE_CHECK(good != nullptr && cut != nullptr);
    if (good == nullptr || cut == nullptr) return;
    const jage::core::json::Value* peak = good->metadata.find("peak_candela");
    JAGE_CHECK(good->imported && peak != nullptr && peak->as_double() == 1000.0);
    std::printf("    the cut file: %s\n", cut->error.c_str());
    JAGE_CHECK(!cut->imported && cut->error.find("lamps/cut.ies:") != std::string::npos && cut->error.find("the file ends where") != std::string::npos);
}
