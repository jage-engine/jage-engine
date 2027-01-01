// Weather and sky (manual 38): the transition and its staircase, time of day, the photometric sky; one test per acceptance line.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "jage/core/command.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/weather/clouds.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/regions.hpp"
#include "jage/weather/weather.hpp"

namespace w = jage::weather;

namespace {
w::Weather read(const char* text) {
    namespace json = jage::core::json;
    w::Weather we;
    json::Value v;
    json::ParseError error;
    std::vector<jage::schema::Issue> issues;
    const jage::schema::Type* type = jage::schema::find_type("Weather");
    JAGE_CHECK(type != nullptr && json::parse(text, v, error) && jage::schema::from_json(*type, v, &we, issues) && issues.empty());
    return we;
}
}  // namespace

// Acceptance (manual 38, "Mist"): a mist saved before its softness keeps the body and the values it left out; without a stored way to gather, and
// in a file of today, the thin haze's defaults stand. A ready setting writes the fields and gives a mist without strength its full one
JAGE_TEST(mist, an_older_mist_keeps_its_body_and_a_setting_writes_the_fields) {
    // a weather of a file from before the haze was the default has none, a new one and one of a file of today have it
    for (const char* older : {R"({"$v": 1, "preset": "Rain"})", R"({"$v": 2, "preset": "Rain"})", R"({"preset": "Rain"})"}) JAGE_CHECK(read(older).mist == 0);
    JAGE_CHECK(w::Weather{}.mist == 1 && read(R"({"$v": 3, "preset": "Rain"})").mist == 1 && read(R"({"$v": 2, "mist": 0.4})").mist == 0.4f && !(w::ResolvedWeather{}.mist > 0));
    const w::Weather old = read(R"({"$v": 2, "mist": 0.7, "mist_gather": 0.5, "mist_height": 40})"), plain = read(R"({"$v": 2, "mist": 1})"), now = read(R"({"$v": 3, "mist": 1, "mist_gather": 0.5})");
    JAGE_CHECK(old.mist == 0.7f && old.mist_density == 0.009f && old.mist_height == 40 && old.mist_patches == 0.8f && old.mist_softness == 0);
    JAGE_CHECK(plain.mist_density == 0.00045f && plain.mist_height == 120 && plain.mist_softness == 1 && now.mist_density == 0.00045f && now.mist_height == 120 && now.mist_softness == 1);
    // a density a file names stays, the haze's of before too
    JAGE_CHECK(read(R"({"$v": 3, "preset": "Rain", "mist_density": 0.0009})").mist_density == 0.0009f && read(R"({"$v": 2, "mist": 1, "mist_density": 0.0009})").mist_density == 0.0009f);
    // each of them written today names version 3 and reads back the same
    const jage::schema::Type& type = *jage::schema::find_type("Weather");
    for (const w::Weather* one : {&old, &plain, &now}) {
        const jage::core::json::Value written = jage::schema::to_json(type, one);
        const std::string text = jage::core::json::write_line(written);
        const w::Weather again = read(text.c_str());
        const jage::core::json::Value* version = written.find("$v");
        JAGE_CHECK(version != nullptr && version->as_int() == 3 && jage::core::json::write_line(jage::schema::to_json(type, &again)) == text);
    }
    const auto settings = w::mist_settings();
    JAGE_CHECK(settings.size() == 3 && settings[0].name == "Thin Haze" && settings[1].name == "Morning Fog" && settings[2].name == "Thick Valley Fog");
    w::Weather we = old;
    w::set_mist(we, settings[0]);
    JAGE_CHECK(we.mist == 0.7f && we.mist_density == 0.00045f && we.mist_height == 120 && we.mist_softness == 1 && we.mist_gather == 1 && we.mist_patches == 0);
    we.mist = 0;
    w::set_mist(we, settings[2]);
    JAGE_CHECK(we.mist == 1 && we.mist_density == 0.014f && we.mist_height == 88 && we.mist_softness == 0);
}

// Acceptance (manual 38, "The clouds' form"): a Custom weather saved before the cloud types keeps the field form and its decks' coverage, a
// preset, a file of today and one that names a cloud type take the types
JAGE_TEST(cloud_form, a_custom_weather_from_before_the_types_keeps_its_clouds) {
    const w::Weather own = read(R"({"$v": 1, "preset": "Custom", "cloud_coverage": 0.85})"), towards = read(R"({"$v": 1, "preset": "Rain", "target": "Custom", "transition_seconds": 10})");
    JAGE_CHECK(own.cloud_form == w::CloudForm::Field && own.cloud_coverage == 0.85f && towards.cloud_form == w::CloudForm::Field);
    JAGE_CHECK(w::resolve(own, 0, 30).cloud_form == w::CloudForm::Field && w::preset_weather(w::WeatherPreset::Rain, towards).cloud_coverage == 0.95f);
    JAGE_CHECK(read(R"({"preset": "Custom"})").cloud_form == w::CloudForm::Field && read(R"({"preset": "Custom", "cloud_type": 0.2})").cloud_form == w::CloudForm::Types);
    JAGE_CHECK(read(R"({"$v": 1, "preset": "Overcast"})").cloud_form == w::CloudForm::Types && read(R"({"$v": 2, "preset": "Custom"})").cloud_form == w::CloudForm::Types);
    // the clouds of one saved before version 3 stay where they were over mountains, a new one's and a file of today's gather there
    JAGE_CHECK(read(R"({"preset": "Rain"})").cloud_terrain == 0 && read(R"({"$v": 2, "preset": "Rain"})").cloud_terrain == 0 && read(R"({"$v": 2, "cloud_terrain": 0.4})").cloud_terrain == 0.4f);
    JAGE_CHECK(read(R"({"$v": 3, "preset": "Rain"})").cloud_terrain == 1 && w::Weather{}.cloud_terrain == 1);
}

// Bug: an override that makes a prefab's Weather Custom, saved before the cloud types, lost its clouds: the instance's component was already of
// version 2 when the override arrived. Scene format 5 writes the form beside it; one saved with a cloud type or in format 5 takes the types.
JAGE_TEST(cloud_form, an_override_to_custom_from_before_the_types_keeps_its_clouds) {
    namespace sc = jage::scene;
    const jage::test::TempDir dir("weather-override");
    const auto write = [&](const char* folder, const char* kind, int version, const std::string& objects) {
        const std::string at = dir.child(folder);
        std::string order;
        std::size_t from = 0, count = 0;
        for (std::size_t line = objects.find('\n'); line != std::string::npos; from = line + 1, line = objects.find('\n', from), ++count) {
            const std::string id = "aaaaa" + std::string(1, static_cast<char>('b' + count));
            order += (order.empty() ? "\"" : ", \"") + id + "\"";
            const std::string body = R"({"id": ")" + id + R"(", "stable": "a0d10000000000)" + (*kind == 'p' ? "a" : "b") + std::to_string(count) + R"(", "name": "W)" + std::to_string(count) + "\", " + objects.substr(from, line - from) + R"(, "children": []})";
            JAGE_CHECK(jage::platform::write_text(at + "/objects/" + id + ".json", body));
        }
        JAGE_CHECK(jage::platform::write_text(at + "/scene.json", R"({"format": "jage-scene", "version": )" + std::to_string(version) + R"(, "name": "w", "kind": ")" + kind + R"(", "objects": [)" + order + "], \"next_id\": 9}"));
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(at, issues) && issues.empty());
        return doc;
    };
    JAGE_CHECK(jage::platform::create_directories(dir.child("prefab") + "/objects") && jage::platform::create_directories(dir.child("old") + "/objects") && jage::platform::create_directories(dir.child("new") + "/objects"));
    const sc::Document prefab = write("prefab", "prefab", 4, "\"components\": {\"Weather\": {\"preset\": \"Overcast\"}}\n");
    const auto instance = [](const char* overrides) { return std::string("\"prefab\": {\"path\": \"prefabs/w\", \"overrides\": {") + overrides + "}}, \"components\": {}\n"; };
    const std::string objects = instance(R"("Weather/preset": "Custom", "Weather/cloud_coverage": 0.85)") + instance(R"("Weather/target": "Custom", "Weather/transition_seconds": 10)") +
                                instance(R"("aaaaab/Weather/preset": 4)") + instance(R"("Weather/preset": "Custom", "Weather/cloud_type": 0.2)") + instance(R"("Weather/preset": "Rain")");
    const auto forms = [&](const char* folder, int version) {
        const sc::Document doc = write(folder, "scene", version, objects);
        sc::Document full;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(sc::expand_prefabs(doc, [&](std::string_view) { return &prefab; }, full, issues) && issues.empty());
        std::string out;
        for (const sc::LocalId id : full.roots()) {
            w::Weather we;
            std::vector<jage::schema::Issue> read;
            const auto& components = full.find(id)->components;
            const auto it = components.find("Weather");
            JAGE_CHECK(it != components.end() && jage::schema::from_json(*jage::schema::find_type("Weather"), it->second, &we, read, sc::scene_ref_codec()) && read.empty());
            for (const jage::schema::Issue& i : read) std::printf("    Weather.%s: %s\n", i.field.c_str(), i.message.c_str());
            out += we.cloud_form == w::CloudForm::Field ? 'F' : 'T';
        }
        return out;
    };
    const std::string old = forms("old", 4), today = forms("new", static_cast<int>(sc::kSceneFormatVersion));
    std::printf("overrides of before %s, of today %s\n", old.c_str(), today.c_str());
    JAGE_CHECK(old == "FFFTT" && today == "TTTTT");
}

// Bug: a weather made Custom lost the height of its clouds and the one it was on its way to
JAGE_TEST(cloud_form, a_weather_made_custom_keeps_the_height_of_its_clouds) {
    w::Weather we;
    we.preset = w::WeatherPreset::Scattered;
    we.cloud_altitude = 700;
    we.target_altitude = 900;
    const w::ResolvedWeather before = w::preset_weather(we.preset, we);
    w::make_custom(we);
    JAGE_CHECK(we.preset == w::WeatherPreset::Custom && we.cloud_altitude == 700 && we.target_altitude == 900);
    JAGE_CHECK(we.cloud_coverage == before.cloud_coverage && we.cloud_peaks == before.cloud_peaks);
}

// Acceptance: a transition is derived from the step counter, ends on the target preset, and its staircase changes at most 24 times.
JAGE_TEST(transition, blends_from_the_clock_and_the_staircase_bounds_rebuilds) {
    w::Weather we;
    we.target = w::WeatherPreset::Storm;
    we.transition_seconds = 60;
    we.transition_start = 300;
    const w::ResolvedWeather start = w::resolve(we, 0, 30), end = w::resolve(we, 300 + 60 * 30, 30);
    const w::ResolvedWeather clear = w::preset_weather(w::WeatherPreset::Clear, we), storm = w::preset_weather(w::WeatherPreset::Storm, we);
    JAGE_CHECK(start.wind_speed == clear.wind_speed && end.wind_speed == storm.wind_speed && end.rain == storm.rain);
    const w::ResolvedWeather mid = w::resolve(we, 300 + 30 * 30, 30);
    JAGE_CHECK(mid.wind_speed > clear.wind_speed && mid.wind_speed < storm.wind_speed && mid.lighting < start.lighting);
    std::uint32_t changes = 0;
    float last = w::resolve_quantized(we, 0, 30).wind_speed;
    for (std::uint64_t step = 1; step < 300 + 70 * 30; ++step) {
        const float q = w::resolve_quantized(we, step, 30).wind_speed;
        if (q != last) ++changes;
        last = q;
    }
    std::printf("staircase changes %u\n", changes);
    JAGE_CHECK(changes <= w::kTransitionSteps);
}

// The staircase: lower is resolve_quantized's bits, the stairs interpolated the continuous weather; wind speed and gust as wind_at scales
JAGE_TEST(stairs, the_lower_stair_is_the_quantized_one_and_the_fraction_the_progress) {
    w::Weather we;
    we.target = w::WeatherPreset::Storm;
    we.transition_seconds = 60;
    we.transition_start = 300;
    std::uint32_t between = 0;
    float worst = 0;
    bool lower_bits = true, upper_next = true, ahead_bits = true;
    for (std::uint64_t step = 0; step < 300 + 70 * 30; step += 7) {
        const w::Stairs s = w::resolve_stairs(we, step, 30);
        const w::ResolvedWeather q = w::resolve_quantized(we, step, 30), r = w::resolve(we, step, 30);
        lower_bits &= s.lower.wind_speed == q.wind_speed && s.lower.rain == q.rain && s.lower.fog_density == q.fog_density && s.lower.gustiness == q.gustiness;
        // the two stairs ahead are the bits the next two stairs resolve to (what the sea prefetches); a stair's edge is skipped
        if (step < 300 || (step - 300) % 75 != 0) {
            const std::uint64_t stair = step < 300 ? 0 : (step - 300) / 75;
            for (std::uint64_t k = 0; k < 2; ++k) {
                const w::ResolvedWeather on = w::resolve_quantized(we, std::min<std::uint64_t>(300 + (stair + 1 + k) * 75 + 1, 300 + 60 * 30), 30);
                ahead_bits &= s.ahead[k].wind_speed == on.wind_speed && s.ahead[k].rain == on.rain && s.ahead[k].fog_density == on.fog_density;
            }
        }
        if (s.fraction > 0) {
            ++between;
            // a stair is 75 steps at 30 Hz: 75 steps on, off a stair's edge, resolve_quantized answers the next stair
            if ((step - 300) % 75 != 0 && step + 75 <= 300 + 60 * 30) upper_next &= s.upper.rain == w::resolve_quantized(we, step + 75, 30).rain;
        }
        worst = std::max(worst, std::fabs(s.lower.rain + (s.upper.rain - s.lower.rain) * s.fraction - r.rain));
        worst = std::max(worst, std::fabs(s.lower.wind_speed + (s.upper.wind_speed - s.lower.wind_speed) * s.fraction - r.wind_speed) / 24.0f);
    }
    std::printf("stairs: %u steps between stairs, worst gap to the continuous weather %.3g\n", between, static_cast<double>(worst));
    JAGE_CHECK(lower_bits && upper_next && ahead_bits && between > 200);
    JAGE_CHECK(worst < 1e-6f);
    // the wind's speed is the scalar wind_at turns into the wind's direction; the gust its share
    const w::ResolvedWeather storm = w::resolve(we, 300 + 60 * 30, 30);
    bool speed_bits = true;
    double steepest = 0;
    float previous = w::gust_envelope(storm.seed, 0);
    for (int i = 1; i <= 3'600'000; ++i) {
        const double t = i * 1e-3;
        const float g = w::gust_envelope(storm.seed, t);
        steepest = std::max(steepest, std::fabs(static_cast<double>(g - previous)) / 1e-3);
        previous = g;
        if (i % 1000 != 0) continue;
        const w::Vec3 v = w::wind_at(storm, t), u = w::wind_vector(w::wind_speed_at(storm, t), storm.wind_direction);
        speed_bits &= v.x == u.x && v.z == u.z && w::gust_at(storm, t) == storm.gustiness * w::gust_envelope(storm.seed, t);
    }
    std::printf("gust envelope: steepest %.4f per second over an hour at 1 ms\n", steepest);
    JAGE_CHECK(speed_bits);
    JAGE_CHECK(steepest < 1.2);
}

// Acceptance: the sun rises at 06:00 in the east, culminates at the peak elevation, sets at 18:00 in the west; the day advances
// with the step counter when a day length is set and holds still without one.
JAGE_TEST(time_of_day, the_sun_follows_the_stylised_arc_on_the_step_clock) {
    w::Sky sky;
    sky.sun_peak_elevation = 50;
    const w::Vec3 rise = w::sun_direction(sky, 6.0), noon = w::sun_direction(sky, 12.0), set = w::sun_direction(sky, 18.0);
    JAGE_CHECK(std::fabs(rise.y) < 1e-6f && rise.x > 0.999f && std::fabs(set.y) < 1e-6f && set.x < -0.999f);
    JAGE_CHECK(std::fabs(std::asin(static_cast<double>(noon.y)) * 180.0 / 3.14159265358979 - 50.0) < 1e-3);
    JAGE_CHECK(w::sun_direction(sky, 0.0).y < -0.7f);
    JAGE_CHECK(w::hours_at(sky, 100000, 30) == static_cast<double>(sky.time_of_day));
    sky.day_length_minutes = 24;
    JAGE_CHECK(std::fabs(w::hours_at(sky, 60 * 30, 30) - (static_cast<double>(sky.time_of_day) + 1.0)) < 1e-9);
}

JAGE_TEST(time_of_day, saved_free_arc_and_replicable_place_survive_a_round_trip) {
    namespace j = jage::core::json;
    const auto& type = *jage::schema::find_type("Sky");
    j::Value old;
    j::ParseError error;
    std::vector<jage::schema::Issue> issues;
    w::Sky sky;
    JAGE_CHECK(j::parse(R"({"time_of_day":8.25,"sun_azimuth":-33,"sun_peak_elevation":49,"moon_phase":0.25})", old, error));
    JAGE_CHECK(jage::schema::from_json(type, old, &sky, issues) && issues.empty() && !sky.sun_by_location);
    const auto bits = [](w::Vec3 v, std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        return std::bit_cast<std::uint32_t>(v.x) == x && std::bit_cast<std::uint32_t>(v.y) == y && std::bit_cast<std::uint32_t>(v.z) == z;
    };
    JAGE_CHECK(bits(w::sun_direction(sky, 8.25), 0x3f6555f5u, 0x3ed6adbau, 0x3e16b2cau));
    sky.sun_by_location = true;
    sky.day_of_year = 172;
    sky.latitude = 47.3f;
    sky.mirror_east = true;
    w::Sky again;
    JAGE_CHECK(jage::schema::from_json(type, jage::schema::to_json(type, &sky), &again, issues) && issues.empty());
    JAGE_CHECK(bits(w::sun_direction(again, 8.25), 0xbf4345ddu, 0x3f235c1fu, 0x3dd65f34u));
    again.sun_by_location = false;
    JAGE_CHECK(bits(w::sun_direction(again, 8.25), 0x3f6555f5u, 0x3ed6adbau, 0x3e16b2cau));
    JAGE_CHECK(bits(w::moon_direction(again, 8.25), 0x3e2ce552u, 0xbf20a506u, 0x3f42943au));
    JAGE_CHECK(w::daylight(again).sunrise == 6 && w::daylight(again).sunset == 18 && w::daylight(again).noon_height == 49);
}

JAGE_TEST(time_of_day, solar_bearings_and_heights_follow_latitude_and_season_in_either_frame) {
    // NOAA noon declination, half day acos(-tan(lat) tan(dec)), rise bearing acos(sin(dec) / cos(lat)).
    struct Reference { float latitude; int day; double rise, east, noon, height, set, west; };
    constexpr Reference cases[] = {
        {47.3f, 172, 4.1305121, 54.06585, 180, 66.15205, 19.8694879, 305.93415},
        {47.3f, 80, 6.0047627, 90.09721, 180, 42.63408, 17.9952373, 269.90279},
        {47.3f, 355, 7.8663618, 125.88043, 180, 19.28011, 16.1336382, 234.11957},
        {0.0f, 172, 6.0000000, 66.54795, 0, 66.54795, 18.0000000, 293.45205},
        {0.0f, 80, 6.0000000, 90.06592, 180, 89.93408, 18.0000000, 269.93408},
        {0.0f, 355, 6.0000000, 113.41989, 180, 66.58011, 18.0000000, 246.58011},
        {-33.9f, 172, 7.1299051, 61.34800, 0, 32.64795, 16.8700949, 298.65200},
        {-33.9f, 80, 5.9970467, 90.07943, 0, 56.16592, 18.0029533, 269.92057},
        {-33.9f, 355, 4.8718837, 118.61151, 0, 79.51989, 19.1281163, 241.38849},
    };
    const auto check = [](w::Vec3 v, double bearing, double height) {
        constexpr double degrees = 180 / 3.14159265358979323846;
        const double az = std::atan2(static_cast<double>(v.x), -static_cast<double>(v.z)) * degrees;
        const double el = std::atan2(static_cast<double>(v.y), std::hypot(static_cast<double>(v.x), static_cast<double>(v.z))) * degrees;
        JAGE_CHECK(std::fabs(std::remainder(az - bearing, 360.0)) < 0.001 && std::fabs(el - height) < 0.001);
    };
    w::Sky sky;
    sky.sun_by_location = true;
    for (const auto& c : cases) {
        sky.latitude = c.latitude;
        sky.day_of_year = c.day;
        const w::Daylight day = w::daylight(sky);
        JAGE_CHECK(day.state == w::SolarDay::Normal && std::fabs(day.noon_height - c.height) < 0.001);
        JAGE_CHECK(std::fabs(day.sunrise - c.rise) < 0.00001 && std::fabs(day.sunset - c.set) < 0.00001);
        for (const bool mirror : {false, true}) {
            sky.mirror_east = mirror;
            for (const float north : {0.0f, 73.0f}) {
                sky.north_degrees = north;
                const double turn = static_cast<double>(north), sign = mirror ? -1.0 : 1.0;
                check(w::sun_direction(sky, day.sunrise), turn + sign * c.east, 0);
                check(w::sun_direction(sky, 12), turn + sign * c.noon, c.height);
                check(w::sun_direction(sky, day.sunset), turn + sign * c.west, 0);
            }
        }
    }
}

JAGE_TEST(time_of_day, a_metre_at_noon_casts_its_march_shadow_north) {
    w::Sky sky;
    sky.sun_by_location = true;
    sky.latitude = 47.3f;
    sky.day_of_year = 80;
    const w::Vec3 sun = w::sun_direction(sky, 12);
    JAGE_CHECK(sun.y > 0 && std::abs(sun.x) < 1e-6f && std::abs(-sun.z / sun.y + 1.08f) < 0.01f);
    JAGE_CHECK(std::abs(sun.z / sun.y - 1.086195f) < 0.00001f);
}

JAGE_TEST(time_of_day, polar_days_and_nights_have_no_crossings_and_repeat_at_midnight) {
    w::Sky sky;
    sky.sun_by_location = true;
    sky.day_length_minutes = 24;
    sky.time_of_day = 23;
    for (const float latitude : {70.0f, 90.0f, -70.0f, -90.0f}) {
        sky.latitude = latitude;
        for (const int day : {172, 355}) {
            sky.day_of_year = day;
            const bool up = (latitude > 0) == (day == 172);
            const auto times = w::daylight(sky);
            JAGE_CHECK(times.state == (up ? w::SolarDay::PolarDay : w::SolarDay::PolarNight));
            JAGE_CHECK(times.sunrise == -1 && times.sunset == -1 && std::isfinite(times.noon_height));
            const double midnight = w::hours_at(sky, 60 * 30, 30);
            JAGE_CHECK(midnight == 0 && w::hours_at(sky, 25 * 60 * 30, 30) == midnight);
            for (const double hour : {midnight, 12.0}) {
                const auto sun = w::sun_direction(sky, hour);
                JAGE_CHECK(std::isfinite(sun.x) && std::isfinite(sun.z) && (up ? sun.y > 0 : sun.y < 0));
            }
        }
    }
}

JAGE_TEST(time_of_day, a_region_moves_the_hour_on_the_same_solar_and_lunar_paths) {
    w::Sky sky;
    sky.sun_by_location = true;
    sky.day_of_year = 172;
    sky.latitude = 47.3f;
    sky.north_degrees = 90;
    sky.mirror_east = true;
    sky.sun_azimuth = 17;
    sky.sun_peak_elevation = 41;
    w::RegionBlend regions;
    regions.layers.push_back({{}, {}, 1});
    regions.layers.front().look.time_of_day = 12;
    regions.coverage = 1;
    regions.apply(sky);
    JAGE_CHECK(sky.time_of_day == 12 && sky.sun_azimuth == 17 && sky.sun_peak_elevation == 41);
    const w::Vec3 sun = w::sun_direction(sky, 12), full = w::moon_direction(sky, 12);
    JAGE_CHECK(sun.x < -0.4f && full.x == -sun.x && full.y == -sun.y && full.z == -sun.z);
    sky.moon_phase = 0.25f;
    const auto first = w::moon_direction(sky, 12);
    JAGE_CHECK(first.z < -0.999f && std::fabs(first.y) < 1e-6f);
    sky.moon_phase = 0;
    const auto fresh = w::moon_direction(sky, 12);
    JAGE_CHECK(fresh.x == sun.x && fresh.y == sun.y && fresh.z == sun.z);
    sky.sun_by_location = false;
    regions.apply(sky);
    JAGE_CHECK(sky.sun_azimuth == 0 && sky.sun_peak_elevation == 55);
}

// Acceptance: the photometric sky: noon daylight on the ground 60 to 110 klx, a blue zenith of thousands of cd/m2, a red sunset,
// the horizon haze one value, and the tables, transmittance and sky view the same bits whatever the worker count (pinned).
JAGE_TEST(sky, the_atmosphere_is_photometric_and_deterministic) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(1);
    const w::ProbeReport one = w::run_probe();
    jage::jobs::stop();
    jage::jobs::start(4);
    const w::ProbeReport four = w::run_probe();
    std::printf("weather probe hash %016llx noon %.0f lux zenith %.0f cd/m2 sunset red/blue %.2f tables %.1f ms on one worker, %.1f on four; sky view %.2f and %.2f ms\n",
                static_cast<unsigned long long>(one.hash), static_cast<double>(one.noon_illuminance), static_cast<double>(one.zenith_luminance),
                static_cast<double>(one.sunset_red_ratio), one.build_ms, four.build_ms, one.view_ms, four.view_ms);
    JAGE_CHECK(one.hash == four.hash);
    JAGE_CHECK(one.noon_illuminance > 60000 && one.noon_illuminance < 110000);
    JAGE_CHECK(one.zenith_luminance > 1500 && one.zenith_luminance < 15000);
    JAGE_CHECK(one.sunset_red_ratio > 2);
    JAGE_CHECK(one.hash == 0xdbc80d6711ae5502ull);
}

namespace {
w::Vec3 towards(double azimuth_degrees, double elevation_degrees) {
    const double a = azimuth_degrees * 3.14159265358979323846 / 180.0, e = elevation_degrees * 3.14159265358979323846 / 180.0;
    return {static_cast<float>(std::cos(e) * std::cos(a)), static_cast<float>(std::sin(e)), static_cast<float>(std::cos(e) * std::sin(a))};
}
double ratio(w::Vec3 a, w::Vec3 b) { return static_cast<double>(a.y) / static_cast<double>(b.y); }
}  // namespace

// Acceptance (manual 38, "The night sky"): the moon's light by its phase against Schaefer 1993's table, its earthshine against Jensen et
// al. 2001, and the star field's count by magnitude against the catalogue's, spread evenly over the sky.
JAGE_TEST(night_sky, the_moon_follows_its_phase_and_the_stars_the_catalogue) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    const double kDeg = 3.14159265358979323846 / 180.0;
    w::Sky sky;
    const auto t = w::cached_tables(w::atmosphere_of(sky, w::ResolvedWeather{}));
    // the moon's illuminance at the ground at its culmination, and its share of the full moon's at the same height
    const auto moon_at = [&](float phase, double& angle, double& ratio) {
        sky.moon_phase = phase;
        const double hour = 12.0 + 24.0 * static_cast<double>(phase);
        const w::Vec3 sun = w::sun_direction(sky, hour), moon = w::moon_direction(sky, hour);
        angle = static_cast<double>(w::moon_phase_angle(sun, moon)) / kDeg;
        ratio = static_cast<double>(w::moon_brightness(w::moon_phase_angle(sun, moon)));
        return static_cast<double>(sky.moon_illuminance) * ratio * static_cast<double>(w::transmittance_towards(*t, 2, moon).y) * static_cast<double>(moon.y);
    };
    double a_full = 0, a_quarter = 0, a_crescent = 0, a_new = 0, r_full = 0, r_quarter = 0, r_crescent = 0, r_new = 0;
    const double full = moon_at(0.5f, a_full, r_full), quarter = moon_at(0.25f, a_quarter, r_quarter), crescent = moon_at(0.125f, a_crescent, r_crescent);
    (void)moon_at(0.0f, a_new, r_new);
    std::printf("moon at culmination: full %.4f lux (phase angle %.1f), first quarter %.5f (%.1f, %.4f of full), crescent %.6f (%.1f, %.5f), new %.2g of full (%.1f)\n", full, a_full, quarter, a_quarter, r_quarter,
                crescent, a_crescent, r_crescent, r_new, a_new);
    // Schaefer 1993, table 5: full 2.91e-2 fc above the air (0.313 lux), quarter 2.65e-3, crescent at 135 degrees 3.37e-4
    JAGE_CHECK(std::fabs(a_full) < 0.01 && std::fabs(a_quarter - 90) < 0.01 && std::fabs(a_crescent - 135) < 0.01 && std::fabs(a_new - 180) < 0.01);
    JAGE_CHECK(std::fabs(static_cast<double>(sky.moon_illuminance) / (2.91e-2 * 10.764) - 1) < 0.01);
    JAGE_CHECK(std::fabs(r_full - 1) < 1e-6 && std::fabs(r_quarter / (2.65e-3 / 2.91e-2) - 1) < 0.01 && std::fabs(r_crescent / (3.37e-4 / 2.91e-2) - 1) < 0.01);
    JAGE_CHECK(full > 0.2 && full < 0.31 && quarter > 0 && crescent > 0);
    // earthshine: Jensen et al. 2001, equation 1, over the solar constant: 0.19 x 0.5 / 1300 at new moon, none at full
    const double es_new = static_cast<double>(w::earthshine(static_cast<float>(180 * kDeg))), es_full = static_cast<double>(w::earthshine(0));
    const double lit_full = static_cast<double>(w::moon_lit_mean(0)), lit_quarter = static_cast<double>(w::moon_lit_mean(static_cast<float>(90 * kDeg))), lit_new = static_cast<double>(w::moon_lit_mean(static_cast<float>(180 * kDeg)));
    std::printf("earthshine over the sunlight: new %.3g, full %.3g; the lit disc's Lommel-Seeliger mean: full %.4f, quarter %.4f, new %.4f\n", es_new, es_full, lit_full, lit_quarter, lit_new);
    JAGE_CHECK(std::fabs(es_new / (0.19 * 0.5 / 1300.0) - 1) < 0.01 && es_full < 1e-9);
    JAGE_CHECK(std::fabs(lit_full - 0.5) < 2e-3 && lit_quarter > 0.05 && lit_quarter < lit_full && lit_new < 1e-3);
    // the stars: the cumulative count by magnitude, its noise 3 sigma plus 5 percent, the two hemispheres alike
    const std::vector<w::Star> stars = w::star_field();
    std::uint32_t brighter[9] = {}, north = 0;
    const double mags[9] = {-1, 0, 1, 2, 3, 4, 5, 6, 6.5};
    for (const w::Star& st : stars) {
        for (int k = 0; k < 9; ++k) brighter[k] += static_cast<double>(st.magnitude) <= mags[k] ? 1u : 0u;
        north += st.direction.y > 0 ? 1u : 0u;
    }
    std::printf("stars %zu (north %u):", stars.size(), north);
    for (int k = 0; k < 9; ++k) std::printf(" <=%.1f %u/%.0f", mags[k], brighter[k], w::star_count_brighter(mags[k]));
    std::printf("\n");
    for (int k = 2; k < 9; ++k) {
        const double want = w::star_count_brighter(mags[k]);
        JAGE_CHECK(std::fabs(static_cast<double>(brighter[k]) - want) < 3.0 * std::sqrt(want) + 0.05 * want);
    }
    JAGE_CHECK(std::fabs(w::star_count_brighter(6.0) - 5126) < 1 && std::fabs(w::star_count_brighter(6.5) - 9110) < 1);
    JAGE_CHECK(std::fabs(static_cast<double>(north) - static_cast<double>(stars.size()) / 2) < 3.0 * std::sqrt(static_cast<double>(stars.size())) / 2);
}

// Acceptance (manual 38, "The night sky"): the airglow is 174e-6 cd/m2 through clear air, dims through haze, stays a number at any fog;
// twilight goes on below nautical dusk with the moon as the reference; a phase that is not a number is the full moon.
JAGE_TEST(night_air, the_airglow_the_twilight_and_the_moon_hold_at_every_input) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    const double kDeg = 3.14159265358979323846 / 180.0;
    const auto dir = [&](double az, double el) { return w::Vec3{static_cast<float>(std::cos(el * kDeg) * std::cos(az * kDeg)), static_cast<float>(std::sin(el * kDeg)), static_cast<float>(std::cos(el * kDeg) * std::sin(az * kDeg))}; };
    const auto lum = [](w::Vec3 v) { return 0.2126 * static_cast<double>(v.x) + 0.7152 * static_cast<double>(v.y) + 0.0722 * static_cast<double>(v.z); };
    const w::Sky sky;
    const w::Vec3 night_sun = dir(0, -40), no_moon = dir(180, -40);
    // the zenith row of the table: the mean of its first row
    const auto zenith = [&](const w::SkyView& v) {
        double sum = 0;
        for (std::uint32_t x = 0; x < w::AtmosphereTables::kViewW; ++x) sum += lum(v.luminance[x]);
        return sum / w::AtmosphereTables::kViewW;
    };
    const auto glow = [&](float fog, float altitude, bool& finite) {
        w::ResolvedWeather r;
        r.present = true;
        r.fog_density = fog;
        const auto t = w::cached_tables(w::atmosphere_of(sky, r));
        const w::SkyView v = w::build_sky_view(*t, altitude, night_sun, sky.sun_illuminance, no_moon, 0, {}, sky.airglow);
        for (const w::Vec3& c : v.luminance) finite = finite && std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z);
        for (const w::Vec3& c : v.air) finite = finite && std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z);
        return zenith(v);
    };
    bool finite = true;
    const double clear = glow(0, 2, finite), storm = glow(0.0036f, 2, finite), above = glow(0.0036f, 5000, finite);
    // under an overcast deck the airglow keeps the deck's share
    const auto t0 = w::cached_tables(w::atmosphere_of(sky, w::ResolvedWeather{}));
    const w::CloudShade deck{1500, 3300, 0.4};
    const double shaded = zenith(w::build_sky_view(*t0, 2, night_sun, sky.sun_illuminance, no_moon, 0, deck, sky.airglow));
    (void)glow(0.1f, 2, finite);
    (void)glow(0.1f, 5000, finite);
    // twilight across nautical dusk with a quarter moon, the moon the reference below it
    const w::Vec3 moon = dir(90, 30);
    const auto t = w::cached_tables(w::atmosphere_of(sky, w::ResolvedWeather{}));
    const float moon_lux = sky.moon_illuminance * w::moon_brightness(1.5707963f);
    const double before = zenith(w::build_sky_view(*t, 2, dir(0, -11.875), sky.sun_illuminance, moon, moon_lux));
    const double after = zenith(w::build_sky_view(*t, 2, moon, moon_lux, dir(0, -12.125), sky.sun_illuminance));
    const double astro = zenith(w::build_sky_view(*t, 2, moon, moon_lux, dir(0, -18.5), sky.sun_illuminance));
    // a phase that is not a number: the full moon opposite the sun
    w::Sky odd;
    odd.moon_phase = std::numeric_limits<float>::quiet_NaN();
    const w::Vec3 s = w::sun_direction(odd, 22.0), m = w::moon_direction(odd, 22.0);
    std::printf("airglow at the zenith: clear %.4g cd/m2, under a deck of 0.4 %.4g, storm haze %.4g, above it at 5 km %.4g, every fog finite %d; twilight at the zenith across -12 degrees %.4g to %.4g, below -18 %.4g; NaN phase moon %.3f %.3f %.3f\n",
                clear, shaded, storm, above, finite ? 1 : 0, before, after, astro, static_cast<double>(m.x), static_cast<double>(m.y), static_cast<double>(m.z));
    JAGE_CHECK(finite);
    JAGE_CHECK(std::fabs(clear / 174e-6 - 1) < 0.03);
    JAGE_CHECK(storm < 0.2 * clear && above < 1.05 * clear / 0.86353);
    JAGE_CHECK(std::fabs(shaded / clear - 0.4) < 0.02);
    JAGE_CHECK(after / before > 0.7 && after / before < 1.3);
    JAGE_CHECK(astro < 0.25 * after);
    JAGE_CHECK(std::fabs(m.x + s.x) < 1e-6f && std::fabs(m.y + s.y) < 1e-6f && std::fabs(m.z + s.z) < 1e-6f);
}

// Acceptance (manual 38, "The atmosphere"): the aerosol and ozone reach the medium, the air under the clouds keeps their share of the
// light, and the table's planet is the ground lit through the air from 2 m to 100 km and from above the atmosphere.
JAGE_TEST(sky_parameters, the_aerosol_the_clouds_shade_and_the_planet_follow_the_sky) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    const w::ResolvedWeather none;
    const w::Sky base;
    const auto tables = [&](const w::Sky& s, const w::ResolvedWeather& r) { return w::cached_tables(w::atmosphere_of(s, r)); };
    const w::Vec3 sun = towards(90, 55), near = towards(90, 52), far = towards(180, 55);
    const auto t0 = tables(base, none);
    const w::Vec3 near0 = w::sky_luminance(*t0, 2, near, sun, base.sun_illuminance), far0 = w::sky_luminance(*t0, 2, far, sun, base.sun_illuminance);
    const w::Vec3 sun0 = w::transmittance_towards(*t0, 2, sun);
    // g: a flatter phase dims the aureole and lifts the sky away from the sun, the transmittance stays
    w::Sky flat = base;
    flat.aerosol_anisotropy = 0.5f;
    const auto tg = tables(flat, none);
    const double g_near = ratio(w::sky_luminance(*tg, 2, near, sun, base.sun_illuminance), near0), g_far = ratio(w::sky_luminance(*tg, 2, far, sun, base.sun_illuminance), far0);
    // albedo 0: no aerosol in-scatter; a red tint: a redder aureole; both keep the extinction
    w::Sky dark = base, red = base;
    dark.aerosol_albedo = 0;
    red.aerosol_tint = {1, 0.5f, 0.5f, 1};
    const auto td = tables(dark, none), tr = tables(red, none);
    const double albedo_near = ratio(w::sky_luminance(*td, 2, near, sun, base.sun_illuminance), near0);
    const w::Vec3 red_near = w::sky_luminance(*tr, 2, near, sun, base.sun_illuminance);
    const double red_shift = (static_cast<double>(red_near.x) / static_cast<double>(red_near.y)) / (static_cast<double>(near0.x) / static_cast<double>(near0.y));
    const double keep_d = ratio(w::transmittance_towards(*td, 2, sun), sun0), keep_r = ratio(w::transmittance_towards(*tr, 2, sun), sun0), keep_g = ratio(w::transmittance_towards(*tg, 2, sun), sun0);
    // a deeper aerosol and no ozone change the sun's light the way their columns say
    w::Sky deep = base, no_ozone = base;
    deep.aerosol_height = 2400;
    no_ozone.ozone = 0;
    const double deep_sun = ratio(w::transmittance_towards(*tables(deep, none), 2, sun), sun0), ozone_sun = ratio(w::transmittance_towards(*tables(no_ozone, none), 2, sun), sun0);
    std::printf("g 0.5: aureole %.3f, 90 degrees away %.3f; albedo 0: aureole %.3f; red tint: red over green %.3f; extinction kept %.7f %.7f %.7f; aerosol 2.4 km: sun %.4f; no ozone: sun %.4f\n",
                g_near, g_far, albedo_near, red_shift, keep_g, keep_d, keep_r, deep_sun, ozone_sun);
    JAGE_CHECK(g_near < 0.7 && g_far > 1.02);
    JAGE_CHECK(albedo_near < 0.55);
    JAGE_CHECK(red_shift > 1.2);
    JAGE_CHECK(std::fabs(keep_g - 1) < 1e-6 && std::fabs(keep_d - 1) < 1e-6 && std::fabs(keep_r - 1) < 1e-6);
    JAGE_CHECK(deep_sun < 0.995 && deep_sun > 0.97);
    JAGE_CHECK(ozone_sun > 1.02 && ozone_sun < 1.06);

    // an overcast's shade: the air under the deck keeps the clouds' share of the light, the air above the deck all of it
    w::ResolvedWeather overcast;
    overcast.present = true;
    overcast.cloud_coverage = 0.85f;
    overcast.cloud_density = 0.7f;
    overcast.lighting = 0.4f;
    overcast.fog_density = 0.0006f;
    const w::CloudShade shade = w::cloud_shade(overcast);
    const auto to = tables(base, overcast);
    const double under_zenith = ratio(w::sky_luminance(*to, 2, {0, 1, 0}, sun, base.sun_illuminance, shade), w::sky_luminance(*to, 2, {0, 1, 0}, sun, base.sun_illuminance));
    const double under_near = ratio(w::sky_luminance(*to, 2, near, sun, base.sun_illuminance, shade), w::sky_luminance(*to, 2, near, sun, base.sun_illuminance));
    const w::Vec3 above_shaded = w::sky_luminance(*to, 3400, {0, 1, 0}, sun, base.sun_illuminance, shade), above = w::sky_luminance(*to, 3400, {0, 1, 0}, sun, base.sun_illuminance);
    std::printf("overcast shade (base %.0f m, top %.0f m, light %.2f): zenith from 2 m %.3f, aureole %.3f of the clear sky's; from 3400 m %.6f\n", shade.base, shade.top, shade.light, under_zenith, under_near,
                ratio(above_shaded, above));
    JAGE_CHECK(shade.base == 1500 && shade.top == 3300 && std::fabs(shade.light - 0.4) < 1e-6);
    // under the clouds' share of 0.4: this deck is nearly closed and spreads the light the haze sent on towards the zenith too
    JAGE_CHECK(under_zenith > 0.3 && under_zenith < 0.95);
    JAGE_CHECK(under_near > 0.05 && under_near < under_zenith);
    // a closed deck spreads the light it lets through: near the sun the air below shines no brighter than the clouds' share over the sky
    w::ResolvedWeather closed = overcast;
    closed.cloud_coverage = 1.0f;
    const auto lum = [&](w::Vec3 view, const w::CloudShade& s) { const w::Vec3 v = w::sky_luminance(*to, 2, view, sun, base.sun_illuminance, s); return static_cast<double>(v.x + v.y + v.z); };
    w::CloudShade whole = w::cloud_shade(closed), beam = whole;
    beam.beam = 1;
    std::printf("the air under a closed deck beside the sun over the zenith's: %.2f, %.2f while its light stayed a beam\n", lum(near, whole) / lum({0, 1, 0}, whole), lum(near, beam) / lum({0, 1, 0}, beam));
    JAGE_CHECK(whole.beam == 0 && w::cloud_shade(none).beam == 1);
    JAGE_CHECK(lum(near, whole) < 2.1 * lum({0, 1, 0}, whole));
    JAGE_CHECK(above_shaded.x == above.x && above_shaded.y == above.y && above_shaded.z == above.z);
    // the ground under the deck: the sun's and the sky's light on it both keep the clouds' share
    const double under_ground = ratio(w::sky_luminance(*to, 2, towards(0, -30), sun, base.sun_illuminance, shade), w::sky_luminance(*to, 2, towards(0, -30), sun, base.sun_illuminance));
    // above the top the transmittance continues the table's: a ray dipping below the horizon from 101 km keeps what it keeps from 99 km on
    double worst_top = 0;
    for (const double el : {-2.0, -4.0, -8.0}) {
        const double r0 = 6360000.0 + 101000.0, r1 = 6360000.0 + 99000.0, mu = std::sin(el * 3.14159265358979323846 / 180.0);
        const double s = -r0 * mu - std::sqrt(r0 * r0 * mu * mu - r0 * r0 + r1 * r1), mu1 = (r0 * mu + s) / r1;
        const double el1 = std::asin(mu1) * 180.0 / 3.14159265358979323846;
        worst_top = std::max(worst_top, std::fabs(ratio(w::transmittance_towards(*t0, 101000, towards(90, el)), w::transmittance_towards(*t0, 99000, towards(90, el1))) - 1));
    }
    std::printf("the ground under the deck %.3f of the unshaded; the transmittance at 101 km against 99 km within %.4f\n", under_ground, worst_top);
    JAGE_CHECK(under_ground > 0.35 && under_ground < 0.45);
    JAGE_CHECK(worst_top < 0.03);
    JAGE_CHECK(w::cloud_shade(none).top == 0 && w::cloud_shade(none).light == 1);

    // the planet: from 2 m the ground 30 degrees down is its albedo times the sun and the sky on it over pi
    const w::Vec3 ground = w::sky_luminance(*t0, 2, towards(0, -30), sun, base.sun_illuminance);
    const double lit = (static_cast<double>(sun0.y) * static_cast<double>(base.sun_illuminance) * static_cast<double>(sun.y) + static_cast<double>(w::sky_irradiance(*t0, 2, sun, base.sun_illuminance).y)) * static_cast<double>(base.ground_albedo.g) / 3.14159265358979323846;
    // from 100 km the ground straight down through the whole air, and from 120 km, above the top, the same; up there space is black
    const w::Vec3 down100 = w::sky_luminance(*t0, 100000, {0, -1, 0}, sun, base.sun_illuminance), down120 = w::sky_luminance(*t0, 120000, {0, -1, 0}, sun, base.sun_illuminance);
    const w::Vec3 up120 = w::sky_luminance(*t0, 120000, {0, 1, 0}, sun, base.sun_illuminance);
    // the night side: the ground under a sun 20 degrees below the horizon is dark
    const w::Vec3 night = w::sky_luminance(*t0, 100000, {0, -1, 0}, towards(90, -20), base.sun_illuminance);
    std::printf("planet: from 2 m %.1f against the ground's light %.1f cd/m2; straight down from 100 km %.1f, from 120 km %.1f, up from 120 km %.3g; the night side %.3g\n", static_cast<double>(ground.y), lit,
                static_cast<double>(down100.y), static_cast<double>(down120.y), static_cast<double>(up120.y), static_cast<double>(night.y));
    JAGE_CHECK(std::fabs(static_cast<double>(ground.y) / lit - 1) < 0.03);
    JAGE_CHECK(down100.y > 0.3f * ground.y && down100.y < 2.0f * ground.y);
    JAGE_CHECK(std::fabs(ratio(down120, down100) - 1) < 0.02);
    JAGE_CHECK(up120.x == 0 && up120.y == 0 && up120.z == 0);
    JAGE_CHECK(night.y < 0.01f * down100.y);
}

namespace {
// the medium's transmittance along a ray from `altitude` by midpoints a quarter metre apart near the ground, coarser above
w::Vec3 brute_transmittance(const w::Atmosphere& a, double altitude, w::Vec3 d) {
    const double r = a.planet_radius + altitude, mu = static_cast<double>(d.y);
    const double exit = -r * mu + std::sqrt(r * r * (mu * mu - 1.0) + a.top_radius * a.top_radius);
    double depth[3] = {0, 0, 0}, s = 0;
    const auto d_ = [](float v) { return static_cast<double>(v); };
    const double ray[3] = {d_(a.rayleigh_scattering.x), d_(a.rayleigh_scattering.y), d_(a.rayleigh_scattering.z)}, oz[3] = {d_(a.ozone_absorption.x), d_(a.ozone_absorption.y), d_(a.ozone_absorption.z)};
    while (s < exit) {
        const double ds = std::min(exit - s, s < 4000 ? 0.25 : s < 40000 ? 2.0 : 20.0);
        const double sm = s + 0.5 * ds, h = std::sqrt(r * r + sm * sm + 2.0 * r * mu * sm) - a.planet_radius;
        const double o = std::max(0.0, 1.0 - std::fabs(h - a.ozone_center) / a.ozone_width);
        for (int c = 0; c < 3; ++c) depth[c] += (ray[c] * std::exp(-h / a.rayleigh_height) + (a.mie_scattering + a.mie_absorption) * std::exp(-h / a.mie_height) + oz[c] * o) * ds;
        s += ds;
    }
    return {static_cast<float>(std::exp(-depth[0])), static_cast<float>(std::exp(-depth[1])), static_cast<float>(std::exp(-depth[2]))};
}
double lux_of(w::Vec3 t, float sun) { return (0.2126 * static_cast<double>(t.x) + 0.7152 * static_cast<double>(t.y) + 0.0722 * static_cast<double>(t.z)) * static_cast<double>(sun); }
}  // namespace

// Acceptance (manual 38, "The atmosphere"): the sun's transmittance is the medium's for every accepted aerosol height, the 100 m layer
// included, its optical depth at noon and at sunset within 1 percent of a quarter-metre integration.
JAGE_TEST(sky_parameters, the_transmittance_holds_for_every_aerosol_height) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    w::ResolvedWeather fog;
    fog.present = true;
    fog.fog_density = 0.003f;
    double worst = 0;
    for (const float height : {100.0f, 1200.0f, 20000.0f}) {
        for (const int which : {0, 1}) {
            w::Sky sky;
            sky.aerosol_height = height;
            w::ResolvedWeather rw;
            if (which == 1) { sky.rayleigh = 0; sky.ozone = 0; rw = fog; }
            const w::Atmosphere a = w::atmosphere_of(sky, rw);
            const auto t = w::cached_tables(a);
            for (const double el : {60.0, 2.0}) {
                const w::Vec3 dir = towards(90, el);
                const w::Vec3 table = w::transmittance_towards(*t, 2, dir), exact = brute_transmittance(a, 2, dir);
                const double got = lux_of(table, sky.sun_illuminance), want = lux_of(exact, sky.sun_illuminance);
                // the optical depth's error where a float still holds the light (above 1e-6 of it)
                const bool held = exact.y > 1e-6f;
                const double err = held ? std::log(static_cast<double>(table.y)) / std::log(static_cast<double>(exact.y)) - 1 : 0.0;
                std::printf("aerosol %.0f m%s, sun %.0f degrees up: direct %.2f lux against the medium's %.2f (%+.2f lux), green %.6g against %.6g, its optical depth %+.3f%%\n", static_cast<double>(height),
                            which == 1 ? " in 0.003 fog without air" : "", el, got, want, got - want, static_cast<double>(table.y), static_cast<double>(exact.y), err * 100.0);
                worst = std::max(worst, std::fabs(err));
                JAGE_CHECK(std::isfinite(got) && (held || got < 1.0));
            }
        }
    }
    std::printf("worst optical depth %.3f%% off the medium's\n", worst * 100.0);
    JAGE_CHECK(worst < 0.01);
}

namespace {
namespace ecs = jage::ecs;
// a route at sea: the world Custom at 6 m/s in light haze; a box zone 400 x 200 x 400 m of fog, rain and wind at x 1000, blend 50 m
ecs::Entity zone_world(ecs::World& world) {
    w::link_weather_components();
    jage::scene::link_builtin_components();
    w::Weather& we = *world.get<w::Weather>(world.create<w::Weather>());
    we.preset = w::WeatherPreset::Custom;
    we.wind_speed = 6;
    we.wind_direction = 40;
    we.fog_density = 0.00027f;
    we.cloud_coverage = 0.35f;
    const ecs::Entity e = world.create<jage::scene::Transform, w::WeatherZone>();
    world.get<jage::scene::Transform>(e)->position = {1000, 0, 0};
    w::WeatherZone& z = *world.get<w::WeatherZone>(e);
    z.preset = w::WeatherPreset::Custom;
    z.wind_speed = 14;
    z.wind_direction = 40;
    z.gustiness = 0.5f;
    z.cloud_coverage = 0.9f;
    z.cloud_density = 0.8f;
    z.rain = 0.8f;
    z.fog_density = 0.006f;
    z.cirrus = 0.1f;
    return e;
}
std::uint64_t weather_bits(const w::ResolvedWeather& r) {
    const float v[11] = {r.wind_speed, r.wind_direction, r.gustiness, r.cloud_coverage, r.cloud_density, r.rain, r.fog_density, r.cirrus, r.lighting, r.cloud_altitude, r.blend};
    return jage::core::xxh64(v, sizeof v, r.seed);
}
}  // namespace

// Acceptance (manual 38, "Weather zones"): a zone's values inside, the world's outside, monotonic across the blend, priority, shapes, its
// transition; 4096 points the same bits with one and four workers (pinned).
JAGE_TEST(zones, inside_its_values_outside_the_worlds_monotonic_across_the_blend) {
    ecs::World world;
    const ecs::Entity zone = zone_world(world);
    const w::ResolvedWeather outside = w::resolve(world, 0, 30), far = w::resolve(world, 0, 30, {0, 1, 0});
    const w::ResolvedWeather inside = w::resolve(world, 0, 30, {1000, 1, 0}), deep = w::resolve(world, 0, 30, {1000 + 200 - 50, 1, 0});
    const w::ResolvedWeather edge = w::resolve(world, 0, 30, {1000 + 200, 1, 0}), beyond = w::resolve(world, 0, 30, {1000 + 200.01f, 1, 0});
    std::printf("outside wind %.2f fog %.5f rain %.2f; inside %.2f %.5f %.2f; at the surface %.2f; 50 m in %.2f\n", static_cast<double>(far.wind_speed), static_cast<double>(far.fog_density),
                static_cast<double>(far.rain), static_cast<double>(inside.wind_speed), static_cast<double>(inside.fog_density), static_cast<double>(inside.rain), static_cast<double>(edge.wind_speed),
                static_cast<double>(deep.wind_speed));
    JAGE_CHECK(weather_bits(far) == weather_bits(outside) && weather_bits(beyond) == weather_bits(outside) && weather_bits(edge) == weather_bits(outside));
    JAGE_CHECK(inside.wind_speed == 14 && inside.fog_density == 0.006f && inside.rain == 0.8f && inside.cloud_coverage == 0.9f && inside.gustiness == 0.5f && inside.cirrus == 0.1f);
    JAGE_CHECK(weather_bits(deep) == weather_bits(inside) && inside.lighting < outside.lighting && inside.seed == outside.seed && inside.cloud_altitude == outside.cloud_altitude);
    // across the blend width every value moves monotonically from the world's to the zone's
    float last_wind = outside.wind_speed, last_fog = outside.fog_density, last_rain = outside.rain, last_cirrus = outside.cirrus;
    std::uint32_t between = 0;
    for (int i = 0; i <= 600; ++i) {
        const float x = 1200.0f + 10.0f - static_cast<float>(i) * 0.1f;
        const w::ResolvedWeather r = w::resolve(world, 0, 30, {x, 1, 0});
        JAGE_CHECK(r.wind_speed >= last_wind && r.fog_density >= last_fog && r.rain >= last_rain && r.cirrus <= last_cirrus);
        if (r.wind_speed > outside.wind_speed && r.wind_speed < inside.wind_speed) ++between;
        last_wind = r.wind_speed; last_fog = r.fog_density; last_rain = r.rain; last_cirrus = r.cirrus;
    }
    JAGE_CHECK(last_wind == inside.wind_speed && between >= 495);
    // a second zone over the first one's half: the higher priority wins where they overlap, at equal priority the higher entity id
    const ecs::Entity calm = world.create<jage::scene::Transform, w::WeatherZone>();
    world.get<jage::scene::Transform>(calm)->position = {1100, 0, 0};
    w::WeatherZone& c = *world.get<w::WeatherZone>(calm);
    c.preset = w::WeatherPreset::Clear;
    c.wind_direction = 40;
    c.priority = -1;
    JAGE_CHECK(w::resolve(world, 0, 30, {1050, 1, 0}).wind_speed == 14);
    c.priority = 0;
    JAGE_CHECK(calm.id() > zone.id() && w::resolve(world, 0, 30, {1050, 1, 0}).wind_speed == 5);
    world.get<w::WeatherZone>(zone)->priority = 1;
    JAGE_CHECK(w::resolve(world, 0, 30, {1050, 1, 0}).wind_speed == 14 && w::resolve(world, 0, 30, {1250, 1, 0}).wind_speed == 5);
    world.destroy(calm);
    // a sphere, and a box turned 45 degrees about +y
    w::WeatherZone& z = *world.get<w::WeatherZone>(zone);
    z.shape = w::ZoneShape::Sphere;
    z.radius = 150;
    JAGE_CHECK(w::resolve(world, 0, 30, {1000, 99, 0}).wind_speed == 14 && w::resolve(world, 0, 30, {1000, 0, 151}).wind_speed == 6);
    z.shape = w::ZoneShape::Box;
    world.get<jage::scene::Transform>(zone)->rotation = {0, 0.38268343f, 0, 0.92387953f};
    JAGE_CHECK(w::resolve(world, 0, 30, {1000 + 200, 1, 0}).wind_speed == 14 && w::resolve(world, 0, 30, {1000 + 145, 1, 145}).wind_speed == 6);
    world.get<jage::scene::Transform>(zone)->rotation = {};
    // the zone's own transition: Custom towards Clear over 60 s from step 300
    z.target = w::WeatherPreset::Clear;
    z.transition_seconds = 60;
    z.transition_start = 300;
    JAGE_CHECK(w::resolve(world, 300, 30, {1000, 1, 0}).wind_speed == 14 && w::resolve(world, 300 + 1800, 30, {1000, 1, 0}).wind_speed == 5);
    const float mid = w::resolve(world, 300 + 900, 30, {1000, 1, 0}).wind_speed, stair = w::resolve_quantized(world, 300 + 905, 30, {1000, 1, 0}).wind_speed;
    JAGE_CHECK(mid > 5 && mid < 14 && stair == mid);
    z.transition_seconds = 0;
    // Weather::sun_light_scale and WeatherZone::sun_light_scale: Clear preset sphere of radius 120 m, blend 60 m, scale 0.30
    {
        ecs::World sw;
        sw.get<w::Weather>(sw.create<w::Weather>())->preset = w::WeatherPreset::Clear;
        const ecs::Entity ze = sw.create<jage::scene::Transform, w::WeatherZone>();
        sw.get<jage::scene::Transform>(ze)->position = {0, 0, 0};
        w::WeatherZone& sz = *sw.get<w::WeatherZone>(ze);
        sz.shape = w::ZoneShape::Sphere;
        sz.radius = 120;
        sz.blend = 60;
        sz.preset = w::WeatherPreset::Clear;
        sz.sun_light_scale = 0.30f;
        JAGE_CHECK(w::resolve(sw, 0, 30, {150, 0, 0}).sun_light_scale == 1.0f);
        JAGE_CHECK(std::fabs(w::resolve(sw, 0, 30, {90, 0, 0}).sun_light_scale - 0.65f) < 1e-5f);
        JAGE_CHECK(std::fabs(w::resolve(sw, 0, 30, {60, 0, 0}).sun_light_scale - 0.30f) < 1e-5f);
        JAGE_CHECK(std::fabs(w::resolve(sw, 0, 30, {0, 0, 0}).sun_light_scale - 0.30f) < 1e-5f);
        float prev = 1.0f;
        for (int i = 0; i <= 60; ++i) {
            const float cur = w::resolve(sw, 0, 30, {120.0f - static_cast<float>(i), 0, 0}).sun_light_scale;
            JAGE_CHECK(cur <= prev + 1e-6f);
            prev = cur;
        }
        JAGE_CHECK(std::fabs(prev - 0.30f) < 1e-5f);
    }
    // 4096 points over the zone and its border, each resolved on the job system: one hash with one and four workers, pinned
    std::uint64_t hashes[2] = {0, 0};
    for (int run = 0; run < 2; ++run) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(run == 0 ? 1 : 4);
        std::vector<std::uint64_t> bits(4096);
        jage::jobs::Counter done;
        jage::jobs::parallel_for(jage::jobs::ParallelForDesc{"weather.zones", "weather", bits.size(), 16, [&](std::size_t b, std::size_t e) {
            for (std::size_t i = b; i < e; ++i) {
                const float x = 760.0f + static_cast<float>(i % 64) * 7.5f, y = static_cast<float>(i / 64) * 3.3f - 10.0f, zz = static_cast<float>(i % 7) * 31.0f - 90.0f;
                bits[i] = weather_bits(w::resolve(world, 450 + i, 30, {x, y, zz}));
            }
        }, &done, nullptr, false});
        jage::jobs::wait(done);
        hashes[run] = jage::core::xxh64(bits.data(), bits.size() * 8, 0);
    }
    jage::jobs::stop();
    std::printf("zones over 4096 points: %016llx with one worker, %016llx with four\n", static_cast<unsigned long long>(hashes[0]), static_cast<unsigned long long>(hashes[1]));
    JAGE_CHECK(hashes[0] == hashes[1] && hashes[0] == 0xb94b8327ff778b1full);
}

// Bug: a zone parented to a moving entity sits where its world transform puts it (LocalToWorld), turned and scaled with its parent,
// and moves when the parent moves.
JAGE_TEST(zone_parent, a_child_zone_follows_its_parents_world_transform) {
    ecs::World world;
    const ecs::Entity zone = zone_world(world);
    w::WeatherZone& z = *world.get<w::WeatherZone>(zone);
    z.size = {400, 200, 100};
    z.blend = 0;
    const ecs::Entity ship = world.create<jage::scene::Transform>();
    jage::scene::Transform& at = *world.get<jage::scene::Transform>(ship);
    at.position = {1000, 0, 0};
    at.rotation = {0, 0.70710678f, 0, 0.70710678f};  // 90 degrees about +y: the zone's x along the world's -z, its z along +x
    world.get<jage::scene::Transform>(zone)->position = {100, 0, 0};
    JAGE_CHECK(jage::ecs::set_parent(world, zone, ship));
    if (!jage::jobs::started()) jage::jobs::start(2);
    jage::scene::TransformSystem transforms;
    const auto update = [&] { world.advance_tick(); (void)transforms.update(world); };
    update();
    const auto wind = [&](float x, float zz) { return w::resolve(world, 0, 30, {x, 1, zz}).wind_speed; };
    std::printf("child zone: at (1000, -290) %.1f m/s, at (1060, -100) %.1f m/s\n", static_cast<double>(wind(1000, -290)), static_cast<double>(wind(1060, -100)));
    // centre (1000, -100): 200 m half edge along -z, 50 m along +x
    JAGE_CHECK(wind(1000, -100) == 14 && wind(1000, -290) == 14 && wind(1000, 90) == 14 && wind(1045, -100) == 14);
    JAGE_CHECK(wind(1060, -100) == 6 && wind(1000, -310) == 6 && wind(1100, 0) == 6);
    // the parent scaled twice: centre (1000, -200), half edges 400 and 100
    world.get<jage::scene::Transform>(ship)->scale = {2, 2, 2};
    update();
    JAGE_CHECK(wind(1000, -590) == 14 && wind(1090, -200) == 14 && wind(1110, -200) == 6 && wind(1000, -610) == 6);
    // the parent moved to the origin: the zone with it
    world.get<jage::scene::Transform>(ship)->position = {0, 0, 0};
    update();
    JAGE_CHECK(wind(0, -200) == 14 && wind(1000, -200) == 6);
    jage::jobs::stop();
}

// Acceptance (manual 38, "The fog layer"): Custom, a transition and a zone carry the layer into the medium; a zero layer changes nothing.
JAGE_TEST(fog_layer, the_weather_carries_the_layer_and_a_zero_layer_changes_nothing) {
    w::Weather we;
    for (int p = 0; p < 4; ++p) JAGE_CHECK(w::preset_weather(static_cast<w::WeatherPreset>(p), we).fog_layer_density == 0);
    we.fog_layer_density = 0.0039f;
    we.fog_layer_height = 120;
    we.fog_layer_albedo = 0.95f;
    JAGE_CHECK(w::preset_weather(w::WeatherPreset::Clear, we).fog_layer_density == 0);
    JAGE_CHECK(w::preset_weather(w::WeatherPreset::Custom, we).fog_layer_density == 0.0039f);
    // Clear to Custom over 60 s: half the density halfway, the height and the albedo the world's throughout
    we.target = w::WeatherPreset::Custom;
    we.transition_seconds = 60;
    const w::ResolvedWeather start = w::resolve(we, 0, 30), mid = w::resolve(we, 30 * 30, 30), end = w::resolve(we, 60 * 30, 30);
    std::printf("fog layer Clear to Custom: %.6f, %.6f, %.6f per m\n", static_cast<double>(start.fog_layer_density), static_cast<double>(mid.fog_layer_density), static_cast<double>(end.fog_layer_density));
    JAGE_CHECK(start.fog_layer_density == 0 && end.fog_layer_density == 0.0039f && std::fabs(mid.fog_layer_density - 0.00195f) < 1e-6f);
    JAGE_CHECK(start.fog_layer_height == 120 && mid.fog_layer_height == 120 && start.fog_layer_albedo == 0.95f);
    // a zone's layer inside it, blended across its edge, the world's height
    ecs::World world;
    const ecs::Entity zone = zone_world(world);
    world.get<w::WeatherZone>(zone)->fog_layer_density = 0.005f;
    world.get<w::WeatherZone>(zone)->size = {400, 200, 400};
    world.get<w::WeatherZone>(zone)->blend = 50;
    const w::ResolvedWeather in = w::resolve(world, 0, 30, {1000, 1, 0}), edge = w::resolve(world, 0, 30, {1000 + 200 - 25, 1, 0}), out = w::resolve(world, 0, 30, {0, 1, 0});
    JAGE_CHECK(in.fog_layer_density == 0.005f && out.fog_layer_density == 0 && edge.fog_layer_density > 0 && edge.fog_layer_density < 0.005f && in.fog_layer_height == 150);
    // the medium: the layer's values, nothing of it at zero, the haze untouched by it
    w::Sky sky;
    w::ResolvedWeather r;
    r.present = true;
    r.fog_density = 0.0002f;
    const w::Atmosphere none = w::atmosphere_of(sky, r);
    r.fog_layer_density = 0.0039f;
    r.fog_layer_height = 150;
    const w::Atmosphere layer = w::atmosphere_of(sky, r);
    JAGE_CHECK(none.fog_layer == 0 && layer.fog_layer == static_cast<double>(0.0039f) && layer.fog_layer_height == 150 && layer.mie_scattering == none.mie_scattering);
    // the audio's fog: the haze plus the layer at the point
    JAGE_CHECK(w::fog_extinction_at(r, 0) == 0.0002f + 0.0039f && std::fabs(w::fog_extinction_at(r, 150) - (0.0002f + 0.0039f / 2.7182818f)) < 1e-7f);
    // a haze scatters white, and never more than it takes
    const w::Vec3 clear = w::air_albedo(none), thick = w::air_albedo(layer);
    JAGE_CHECK(clear.x < clear.z && clear.z < 1 && thick.x > clear.x && thick.x < 1 && thick.z - thick.x < 0.1f * (clear.z - clear.x));
}

// A weather of every older version has its own fog; the Environment's is chosen by name, goes through the file, and the weather has none of its own then
JAGE_TEST(fog_layer, an_older_weather_keeps_its_own_fog_and_a_scene_can_name_the_environments) {
    for (const char* text : {R"({"preset": "Rain"})", R"({"$v": 1, "preset": "Custom", "rain": 0.7})", R"({"$v": 2, "preset": "Custom", "rain": 0.7})", R"({"$v": 3, "preset": "Custom", "rain": 0.7})"})
        JAGE_CHECK(read(text).fog_source == w::FogSource::Weather);
    w::Weather we = read(R"({"$v": 3, "preset": "Rain", "fog_source": "Environment"})");
    JAGE_CHECK(we.fog_source == w::FogSource::Environment);
    const jage::schema::Type* type = jage::schema::find_type("Weather");
    JAGE_CHECK(type != nullptr && read(jage::core::json::write(jage::schema::to_json(*type, &we)).c_str()).fog_source == w::FogSource::Environment);
    const w::ResolvedWeather r = w::resolve(we, 0, 30);
    JAGE_CHECK(r.fog_source == w::FogSource::Environment && r.rain == 0.6f && w::fog_extinction_at(r, 2) == 0);
    we.fog_source = w::FogSource::Weather;
    JAGE_CHECK(w::fog_extinction_at(w::resolve(we, 0, 30), 2) > 0);
}

// Acceptance (manual 38, "The fog layer"): 1 km of visibility, the day bright inside, above it the clear sky and the light the layer throws up, the column exact, deterministic.
JAGE_TEST(fog_layer, hides_at_a_kilometre_keeps_the_day_bright_and_the_sky_above_clear) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(1);
    const w::FogLayerReport one = w::run_fog_layer_probe();
    jage::jobs::stop();
    jage::jobs::start(4);
    const w::FogLayerReport r = w::run_fog_layer_probe();
    jage::jobs::stop();
    std::printf("fog layer: visibility %.0f m (haze %.0f m), column error %.2e, span error %.2e; at 2 m %.0f lux in the layer, %.0f clear, %.0f in the haze; sun %.3f (haze %.4f) of clear; "
                "at 1000 m sun %.5f, zenith %.5f, sky %.4f of clear; tables %.1f ms (clear %.1f), sky view %.2f ms; hash %016llx and %016llx\n",
                r.visibility_m, r.haze_visibility_m, r.column_error, r.span_error, static_cast<double>(r.layer_lux), static_cast<double>(r.clear_lux), static_cast<double>(r.haze_lux),
                static_cast<double>(r.layer_sun), static_cast<double>(r.haze_sun), static_cast<double>(r.above_sun), static_cast<double>(r.above_zenith), static_cast<double>(r.above_sky),
                r.layer_build_ms, r.clear_build_ms, r.layer_view_ms, static_cast<unsigned long long>(one.hash), static_cast<unsigned long long>(r.hash));
    JAGE_CHECK(r.hash != 0 && one.hash == r.hash);
    JAGE_CHECK(r.visibility_m > 900 && r.visibility_m < 1050 && r.haze_visibility_m > 900 && r.haze_visibility_m < 1050);
    JAGE_CHECK(r.column_error < 1e-3 && r.span_error < 1e-3 && r.span_error > 0);
    JAGE_CHECK(r.layer_lux > 0.75f * r.clear_lux && r.haze_lux > 0.3f * r.clear_lux && r.haze_lux < 0.75f * r.clear_lux);
    JAGE_CHECK(r.layer_sun > 0.3f && r.layer_sun < 0.6f && r.haze_sun < 0.01f);
    JAGE_CHECK(std::fabs(r.above_sun - 1) < 0.005f && r.above_zenith > 1 && r.above_zenith < 1.05f && r.above_sky > 1 && r.above_sky < 1.05f);
}

// Bug: any layer switched the rows of the multiple scattering, so one that fades in stepped the sky with its first frame: a clear day's
// zenith by 3 percent, a rainy one's by 70.
JAGE_TEST(fog_layer, a_trace_of_a_layer_leaves_every_weathers_sky_as_it_is) {
    if (!jage::jobs::started()) jage::jobs::start(2);
    const w::Sky sky;
    const w::Vec3 sun = w::sun_direction(sky, 10.0);
    for (int p = 0; p < 4; ++p) {
        w::Weather we;
        we.preset = static_cast<w::WeatherPreset>(p);
        w::Atmosphere air = w::atmosphere_of(sky, w::resolve(we, 0, 30));
        const w::AtmosphereTables without = w::build_tables(air);
        air.fog_layer = 1e-9;
        const w::AtmosphereTables with = w::build_tables(air);
        for (const float altitude : {2.0f, 1000.0f, 9000.0f}) {
            const double zenith = ratio(w::sky_luminance(with, altitude, {0, 1, 0}, sun, sky.sun_illuminance), w::sky_luminance(without, altitude, {0, 1, 0}, sun, sky.sun_illuminance));
            const double light = ratio(w::sky_irradiance(with, altitude, sun, sky.sun_illuminance), w::sky_irradiance(without, altitude, sun, sky.sun_illuminance));
            if (altitude == 2.0f) std::printf("    preset %d with 1e-9 per m: the zenith %.7f, the sky's light %.7f of the day without\n", p, zenith, light);
            JAGE_CHECK(std::fabs(zenith - 1) < 1e-4 && std::fabs(light - 1) < 1e-4);
        }
    }
    jage::jobs::stop();
}

// Bug (review): a ray straight down from a radius through the planet's centre made the layer's integral 0 / 0, NaN into the column and the span.
JAGE_TEST(fog_layer, a_ray_straight_down_has_no_nan_span_and_is_ended_by_the_ground) {
    w::Sky sky;
    w::ResolvedWeather r;
    r.present = true;
    r.fog_layer_density = 0.0039f;
    r.fog_layer_height = 150;
    const w::Atmosphere a = w::atmosphere_of(sky, r);
    const double inf = std::numeric_limits<double>::infinity();
    for (const double altitude : {0.0, 2.0, 150.0, 6000.0}) {
        for (const double mu : {-1.0, -1.0 + 1e-15, -1.0 + 1e-9, -0.5}) {
            // to infinity, past the planet's centre and (for the level ray) exactly to it
            for (const double s1 : {inf, 1e7, 2e7, a.planet_radius + altitude}) {
                const double span = w::fog_layer_span(a, altitude, mu, 0, s1);
                JAGE_CHECK(!std::isnan(span) && span > 1e3);
            }
        }
        // from a point at or past the planet's centre: the same
        JAGE_CHECK(!std::isnan(w::fog_layer_span(a, altitude, -1.0, a.planet_radius + altitude, inf)));
        JAGE_CHECK(!std::isnan(w::fog_layer_column(a, altitude, {0, -1, 0})));
    }
    // a finite span down to the ground stays the closed form of its rays
    JAGE_CHECK(std::fabs(w::fog_layer_span(a, 100, -1.0, 0, 100) - 150.0 * (1.0 - std::exp(-100.0 / 150.0))) < 1e-3 * 150.0);
}

JAGE_TEST(fog_layer, the_rising_column_tracks_the_gaussian_integral) {
    const w::Atmosphere air = w::atmosphere_of(w::Sky{}, w::ResolvedWeather{});
    const double h = air.fog_layer_height, r = air.planet_radius;
    double worst = 0;
    for (int i = 0; i <= 4096; ++i) {
        const double z = i * (25.0 / 4096.0);
        const double mu = z / std::sqrt(r / (2.0 * h) + z * z);
        const double scale = std::sqrt(2.0 * r * h / (1.0 - mu * mu));
        const double reference = 0.88622692545275801 * scale * std::exp(z * z) * std::erfc(z);
        const double column = w::fog_layer_span(air, 0, mu, 0, std::numeric_limits<double>::infinity());
        if (!std::isfinite(column)) { JAGE_CHECK(std::isfinite(column)); return; }
        worst = std::max(worst, std::fabs(column / reference - 1.0));
    }
    std::printf("    rising column max relative error %.10g\n", worst);
    JAGE_CHECK(worst < 1.1e-8);
}

// Bug: from sea level, on the planet's sphere itself, rounding put the ground in the way of a fifth of the directions above the horizon.
JAGE_TEST(fog_layer, a_body_above_the_horizon_has_its_column_from_sea_level_at_every_hour) {
    w::Sky sky;
    sky.sun_peak_elevation = 67.400383f;
    sky.sun_azimuth = -180;
    w::ResolvedWeather r;
    r.present = true;
    r.fog_layer_density = 0.0033f;
    r.fog_layer_height = 80;
    const w::Atmosphere a = w::atmosphere_of(sky, r);
    int blocked = 0, rising = 0;
    double least = std::numeric_limits<double>::infinity();
    for (int i = 0; i < 100000; ++i) {
        const double column = w::fog_layer_column(a, 0, towards(30, 0.01 + (90.0 - 0.01) * i / 99999.0));
        if (!(column > 0)) { ++blocked; continue; }
        // within twice erfcx's fractional error, which shows at the zenith, where the flat form takes over
        if (column > least * (1 + 2.2e-8)) ++rising;
        least = std::min(least, column);
    }
    int hours = 0, dark = 0, night = 0, lit = 0;
    for (int i = 0; i < 24000; ++i) {
        const double hour = static_cast<double>(static_cast<float>(i * 0.001));
        for (const w::Vec3 body : {w::sun_direction(sky, hour), w::moon_direction(sky, hour)}) {
            const double column = w::fog_layer_column(a, 0, body);
            if (body.y >= 0) { ++hours; dark += column > 0 ? 0 : 1; }
            else { ++night; lit += column == 0 ? 0 : 1; }
        }
    }
    std::printf("fog layer from sea level: %d of 100000 directions blocked, %d out of order; %d of %d hours above the horizon dark, %d of %d below it lit\n", blocked, rising, dark, hours, lit, night);
    JAGE_CHECK(blocked == 0 && rising == 0);
    JAGE_CHECK(hours > 20000 && dark == 0);
    JAGE_CHECK(night > 20000 && lit == 0);
    // the light itself below the horizon
    if (!jage::jobs::started()) jage::jobs::start(0);
    const auto t = w::cached_tables(a);
    for (const double hour : {0.0, 3.0, 5.9, 18.1, 21.0}) JAGE_CHECK(w::transmittance_towards(*t, 2, w::sun_direction(sky, hour)).y == 0 && w::sun_share(*t, 2, w::sun_direction(sky, hour)).aerosol == 0);
}

// Bug: the orders above the first closed at each height alone, so in thick haze no light came down to the ground: Storm's horizon was brown
// and a sixteenth of what it is. The figures are a backward Monte Carlo of the same air, cd/m2 (manual 38, "Every order at once").
JAGE_TEST(sky, thick_haze_keeps_its_light_near_the_ground) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    const w::Sky sky;
    const w::Vec3 sun = w::sun_direction(sky, 10.0);
    const auto seen = [&](w::WeatherPreset preset, w::Vec3& horizon, w::Vec3& zenith) {
        w::Weather weather;
        weather.preset = preset;
        const auto t = w::cached_tables(w::atmosphere_of(sky, w::resolve(weather, 0, 60)));
        horizon = w::horizon_haze(*t, 2, sun, sky.sun_illuminance);
        zenith = w::sky_luminance(*t, 2, {0, 1, 0}, sun, sky.sun_illuminance);
    };
    struct Simulated { w::WeatherPreset preset; const char* name; float horizon, zenith, most = 1.2f; };
    for (const Simulated& s : {Simulated{w::WeatherPreset::Overcast, "Overcast", 10726, 6011}, {w::WeatherPreset::Rain, "Rain", 10228, 15633}, {w::WeatherPreset::Storm, "Storm", 8634, 16462, 1.25f}}) {
        w::Vec3 horizon, zenith;
        seen(s.preset, horizon, zenith);
        const float share = (horizon.y / zenith.y) / (s.horizon / s.zenith);
        std::printf("%s at 10:00: horizon %.0f %.0f %.0f, zenith %.0f %.0f %.0f cd/m2, horizon over zenith %.3f of the simulation's\n", s.name, static_cast<double>(horizon.x), static_cast<double>(horizon.y), static_cast<double>(horizon.z), static_cast<double>(zenith.x), static_cast<double>(zenith.y), static_cast<double>(zenith.z), static_cast<double>(share));
        JAGE_CHECK(share > 0.8f && share < s.most);
        JAGE_CHECK(horizon.x < 1.1f * horizon.z);
    }
}

// Bug: the table took light the haze sends on forwards as spread evenly and left out the sky's light the ground throws back, so the horizon
// was too dark in every weather, on a clear evening by a third. The figures are the same simulation's, green, cd/m2.
JAGE_TEST(sky, the_horizon_holds_the_light_the_haze_sends_forwards) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    const w::Sky sky;
    struct Simulated { w::WeatherPreset preset; const char* name; float sun_y, horizon, within; };
    for (const Simulated& s : {Simulated{w::WeatherPreset::Clear, "Clear", 0.7094f, 8988, 0.1f}, {w::WeatherPreset::Clear, "Clear", 0.3f, 11735, 0.2f}, {w::WeatherPreset::Clear, "Clear", 0.1f, 4829, 0.15f},
                               {w::WeatherPreset::Overcast, "Overcast", 0.7094f, 10726, 0.1f}, {w::WeatherPreset::Rain, "Rain", 0.7094f, 10228, 0.1f}, {w::WeatherPreset::Storm, "Storm", 0.7094f, 8634, 0.15f}}) {
        w::Weather weather;
        weather.preset = s.preset;
        const auto t = w::cached_tables(w::atmosphere_of(sky, w::resolve(weather, 0, 60)));
        const w::Vec3 sun{std::sqrt(1.0f - s.sun_y * s.sun_y), s.sun_y, 0};
        const w::Vec3 horizon = w::horizon_haze(*t, 2, sun, sky.sun_illuminance), zenith = w::sky_luminance(*t, 2, {0, 1, 0}, sun, sky.sun_illuminance);
        std::printf("%s, sun at %.4f: horizon %.0f %.0f %.0f, zenith %.0f %.0f %.0f cd/m2, the simulation's horizon %.0f\n", s.name, static_cast<double>(s.sun_y), static_cast<double>(horizon.x), static_cast<double>(horizon.y), static_cast<double>(horizon.z), static_cast<double>(zenith.x), static_cast<double>(zenith.y), static_cast<double>(zenith.z), static_cast<double>(s.horizon));
        JAGE_CHECK(std::fabs(horizon.y / s.horizon - 1.0f) < s.within);
    }
}

// Bug: the table knew how much light is around a point and not where it comes from, so a clear zenith was too bright, half as bright again
// with the sun at 6 degrees, and a storm's a third too dark. The figures are the same simulation's, green, cd/m2.
JAGE_TEST(sky, the_zenith_holds_the_direction_the_light_comes_from) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    const w::Sky sky;
    struct Simulated { w::WeatherPreset preset; const char* name; float sun_y, zenith, within; };
    for (const Simulated& s : {Simulated{w::WeatherPreset::Clear, "Clear", 0.7094f, 2586, 0.1f}, {w::WeatherPreset::Clear, "Clear", 0.3f, 1110, 0.1f}, {w::WeatherPreset::Clear, "Clear", 0.1f, 545, 0.1f},
                               {w::WeatherPreset::Overcast, "Overcast", 0.7094f, 6011, 0.2f}, {w::WeatherPreset::Rain, "Rain", 0.7094f, 15633, 0.2f}, {w::WeatherPreset::Storm, "Storm", 0.7094f, 16462, 0.1f}}) {
        w::Weather weather;
        weather.preset = s.preset;
        const auto t = w::cached_tables(w::atmosphere_of(sky, w::resolve(weather, 0, 60)));
        const w::Vec3 sun{std::sqrt(1.0f - s.sun_y * s.sun_y), s.sun_y, 0};
        const float zenith = w::sky_luminance(*t, 2, {0, 1, 0}, sun, sky.sun_illuminance).y;
        std::printf("%s, sun at %.4f: zenith %.0f cd/m2, the simulation's %.0f\n", s.name, static_cast<double>(s.sun_y), static_cast<double>(zenith), static_cast<double>(s.zenith));
        JAGE_CHECK(std::fabs(zenith / s.zenith - 1.0f) < s.within);
    }
}

// Bug: the light the haze sends on forwards joined the table as light from all round, so the horizon opposite a low sun was 2.3 to 2.6 times as
// bright as it is and the one under the sun a third too dark. The figures are sky_reference.cpp's, cd/m2 and lx (manual 38).
struct AirCase { const char* name; float haze, layer, ground, eye, sun, g = 0.8f, turbidity = 1; };
struct SkyFigures { double under, across, opposite, ground; };
w::AtmosphereTables tables_of(const AirCase& c, bool nothing_taken = false) {
    w::Sky sky;
    sky.ground_albedo = {c.ground, c.ground, c.ground, 1};
    sky.aerosol_anisotropy = c.g;
    sky.turbidity = c.turbidity;
    w::ResolvedWeather r{};
    r.present = true;
    r.fog_density = c.haze; r.fog_layer_density = c.layer; r.fog_layer_height = 80; r.fog_layer_albedo = 0.99f;
    w::Atmosphere a = w::atmosphere_of(sky, r);
    if (nothing_taken) { a.mie_scattering += a.mie_absorption; a.mie_absorption = 0; a.fog_layer_albedo = 1; a.ozone_absorption = {0, 0, 0}; }
    return w::build_tables(a);
}
w::Vec3 up_at(double degrees, double azimuth) {
    const double e = degrees * 0.017453292519943295, z = azimuth * 0.017453292519943295;
    return {static_cast<float>(std::cos(e) * std::cos(z)), static_cast<float>(std::sin(e)), static_cast<float>(std::cos(e) * std::sin(z))};
}
double luminance_of(w::Vec3 c) { return 0.2126 * static_cast<double>(c.x) + 0.7152 * static_cast<double>(c.y) + 0.0722 * static_cast<double>(c.z); }

JAGE_TEST(sky, the_haze_sends_its_light_on_from_the_sun_s_side) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    constexpr float lux = 110000;
    struct Row { AirCase air; double up; SkyFigures reference, within; };
    const Row rows[] = {
        {{"clear, sun at 45", 0.0002f, 0, 0.3f, 2, 45}, 1, {17358, 7113, 6787, 24749}, {0.25, 0.25, 0.25, 0.05}},
        {{"clear, sun at 10", 0.0002f, 0, 0.3f, 2, 10}, 1, {54810, 2287, 2327, 0}, {0.25, 0.25, 0.25, 0}},
        {{"clear, sun at 3", 0.0002f, 0, 0.3f, 2, 3}, 1, {5329, 637, 682, 2585}, {0.25, 0.3, 0.25, 0.05}},  // across it is 1.28
        {{"clear over snow, sun at 45", 0.0002f, 0, 0.8f, 2, 45}, 0, {24492, 0, 14903, 29381}, {0.25, 0, 0.25, 0.05}},
        {{"thick haze, sun at 45", 0.0015f, 0, 0.2f, 2, 45}, 0, {16867, 0, 5539, 56489}, {0.3, 0, 0.3, 0.15}},
        {{"thick haze, sun at 10", 0.0015f, 0, 0.2f, 2, 10}, 0, {2580, 0, 992, 7904}, {0.3, 0, 0.3, 0.15}},
        {{"over a fog layer, sun at 45", 0.00005f, 0.0191f, 0.2f, 215, 45}, 0, {20577, 0, 5971, 53800}, {0.35, 0, 0.3, 0.15}},  // under it is 0.69
        {{"in a fog layer, sun at 40", 0.00005f, 0.0191f, 0.2f, 2, 40}, 0, {19365, 0, 4807, 48118}, {0.3, 0, 0.3, 0.15}},
        // phases and a depth the powers of the share that stays were not fitted at; with the sun at 3 it is 0.59 under it and 1.42 across
        {{"haze, g 0.6, sun at 3", 0.0006f, 0, 0.3f, 2, 3, 0.6f}, 1, {652, 449, 431, 2137}, {0.25, 0.25, 0.25, 0.1}},
        {{"haze, g 0.85, sun at 10", 0.0006f, 0, 0.3f, 2, 10, 0.85f}, 1, {18610, 1834, 1674, 9659}, {0.25, 0.3, 0.25, 0.1}},
        {{"haze, g 0.85, sun at 3", 0.0006f, 0, 0.3f, 2, 3, 0.85f}, 1, {1716, 484, 498, 2385}, {0.45, 0.45, 0.25, 0.1}}};
    for (const Row& row : rows) {
        const w::AtmosphereTables t = tables_of(row.air);
        const w::Vec3 sun = up_at(static_cast<double>(row.air.sun), 0);
        const auto look = [&](double azimuth) { return luminance_of(w::sky_luminance(t, row.air.eye, up_at(row.up, azimuth), sun, lux)); };
        const SkyFigures now{look(0), look(90), look(180), luminance_of(w::sky_irradiance(t, 1, sun, lux))};
        const auto check = [&](const char* where, double v, double reference, double within) {
            if (!(reference > 0)) return;
            std::printf("%s, %s: %.0f, the reference %.0f, %.2f of it\n", row.air.name, where, v, reference, v / reference);
            JAGE_CHECK(std::fabs(v / reference - 1.0) < within);
        };
        check("under the sun", now.under, row.reference.under, row.within.under);
        check("across", now.across, row.reference.across, row.within.across);
        check("opposite the sun", now.opposite, row.reference.opposite, row.within.opposite);
        check("on the ground", now.ground, row.reference.ground, row.within.ground);
    }
}

// Bug: a light under the horizon had the depth of a fog layer through the planet, infinite, and infinite less infinite is no number: with any
// fog layer the table's rows of a set sun held none, and the picture had no sky. Nor may haze so thick that nothing is left of the light make one.
JAGE_TEST(sky, every_figure_of_a_fog_layer_is_a_number) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    const auto number = [](w::Vec3 c) { return std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z) && c.x >= 0 && c.y >= 0 && c.z >= 0; };
    std::size_t asked = 0, wrong = 0;
    const auto ask = [&](bool good) { ++asked; wrong += good ? 0u : 1u; };
    struct Air { float haze, height, density, phase = 0.8f, blue = 1; };
    std::vector<Air> airs;
    for (const float haze : {0.00015f, 0.003f, 0.03f})
        for (const float height : {10.0f, 40.0f, 80.0f, 400.0f})
            for (const float density : {0.0005f, 0.002f, 0.05f}) airs.push_back({haze, height, density});
    airs.insert(airs.end(), {{0.0015f, 80, 0.0005f, 0.5f}, {0.1f, 5000, 0.1f, 0.5f}, {0.006f, 80, 0.02f, 0.95f}, {0.1f, 5000, 0.1f, 0.95f}, {0.003f, 80, 0.002f, 0, 10}, {0, 80, 0.002f, 0.8f, 10}});
    for (const Air& air : airs) {
        w::ResolvedWeather r{};
        r.present = true;
        r.fog_density = air.haze; r.fog_layer_density = air.density; r.fog_layer_height = air.height; r.fog_layer_albedo = 0.99f;
        w::Sky sky;
        sky.aerosol_anisotropy = air.phase; sky.rayleigh = air.blue;
        const w::AtmosphereTables t = w::build_tables(w::atmosphere_of(sky, r));
        for (const w::Vec3& c : t.transmittance) ask(number(c));
        for (const float c : t.kept) ask(std::isfinite(c));
        for (const float c : t.onward) ask(std::isfinite(c));
        for (const w::Vec3& c : t.multiple) ask(number(c));
        for (const w::AtmosphereTables::Moments& m : t.moments) ask(std::isfinite(m.lean) && std::isfinite(m.flat));
        for (const w::Vec3& c : t.ground_sky) ask(number(c));
        for (const float eye : {0.0f, 2.0f, 215.0f, 3000.0f}) {
            for (int sun = -20; sun <= 90; sun += 10) {
                const w::Vec3 body = up_at(sun, 0);
                const w::SunShare share = w::sun_share(t, eye, body);
                ask(number(t.multiple_at(static_cast<float>(t.atmosphere.planet_radius) + eye, body.y)) && std::isfinite(share.rayleigh) && std::isfinite(share.aerosol));
                for (const double up : {-90.0, -5.0, 0.0, 1.0, 45.0, 90.0})
                    for (const double round : {0.0, 90.0, 180.0}) ask(number(w::sky_luminance(t, eye, up_at(up, round), body, 110000)));
            }
        }
    }
    std::printf("%zu figures, %zu of them no number\n", asked, wrong);
    JAGE_CHECK(asked > 100000 && wrong == 0);
}

// Bug: where the haze left less than 1e-30 of the beam, all the light it had sent on went out at once. With the narrowest phase that is a
// hundredth of the sun's light: the horizon under a sinking sun must fall evenly.
JAGE_TEST(sky, a_sun_sinking_into_thick_haze_goes_out_evenly) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    const w::AtmosphereTables t = tables_of({"", 0.006f, 0, 0.3f, 2, 0, 0.95f});
    const auto under = [&](double sun) { return luminance_of(w::sky_luminance(t, 2, up_at(sun, 0), up_at(sun, 0), 110000)); };
    double before = under(8.1), last = 0, jump = 0;
    for (int i = 80; i >= 40; --i) {
        const double now = under(0.1 * i), step = now / before;
        if (last > 0) jump = std::max(jump, std::fabs(step / last - 1));
        last = step; before = now;
    }
    std::printf("the largest change from one tenth of a degree to the next %.4f\n", jump);
    JAGE_CHECK(jump < 0.01);
}

// Bug: the ground threw the sky's light back as if it came from below as well, so over white ground more light left the air than came in.
JAGE_TEST(sky, no_more_light_leaves_than_comes_in) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    // at the edges the sky goes on evenly: a haze that scatters evenly against nearly evenly, a fog layer in air without haze against hardly any
    const auto level = [](const AirCase& c) { return luminance_of(w::sky_luminance(tables_of(c), 2, up_at(0, 0), up_at(static_cast<double>(c.sun), 0), 110000)); };
    const double even = level({"", 0.0015f, 0, 0.3f, 2, 10, 0}) / level({"", 0.0015f, 0, 0.3f, 2, 10, 0.01f});
    const double alone = level({"", 0, 0.0191f, 0.3f, 2, 45, 0.8f, 0}) / level({"", 0, 0.0191f, 0.3f, 2, 45, 0.8f, 0.01f});
    std::printf("an even haze %.3f of a nearly even one, a fog layer alone %.3f of one in thin haze\n", even, alone);
    JAGE_CHECK(std::fabs(even - 1) < 0.02 && std::fabs(alone - 1) < 0.02);
    for (const AirCase& c : {AirCase{"clear", 0, 0, 1, 2, 45}, {"haze", 0.0002f, 0, 1, 2, 45}, {"haze over snow", 0.0002f, 0, 0.8f, 2, 45}, {"thick haze", 0.0015f, 0, 1, 2, 45},
                             {"thick haze, low sun", 0.0015f, 0, 1, 2, 10}, {"fog layer", 0.00005f, 0.0191f, 1, 2, 45}}) {
        const w::AtmosphereTables t = tables_of(c, true);
        const w::Vec3 sun = up_at(static_cast<double>(c.sun), 0);
        constexpr int kRings = 100, kRays = 32;
        double up = 0;
        for (int i = 0; i < kRings; ++i) {
            const double down = std::asin(std::sqrt((i + 0.5) / kRings)) / 0.017453292519943295;
            for (int k = 0; k < kRays; ++k) up += luminance_of(w::sky_luminance(t, 99000, up_at(-down, (k + 0.5) * 360.0 / kRays), sun, 1));
        }
        // at 99 km the planet fills a little less than the half below
        const double share = up * 3.14159265358979 / (kRings * kRays) / static_cast<double>(sun.y) * (6459.0 * 6459.0) / (6360.0 * 6360.0);
        std::printf("%s: %.3f of what comes in leaves\n", c.name, share);
        JAGE_CHECK(share < 1.03);
        JAGE_CHECK(share > (c.ground < 1 ? 0.75 : 0.9));
    }
}

// Equal atmospheres share their tables whatever their padding holds.
JAGE_TEST(sky, equal_atmospheres_share_their_tables_whatever_their_padding_holds) {
    alignas(w::Atmosphere) unsigned char a_bytes[sizeof(w::Atmosphere)], b_bytes[sizeof(w::Atmosphere)];
    std::memset(a_bytes, 0xAB, sizeof a_bytes);
    std::memset(b_bytes, 0xCD, sizeof b_bytes);
    const w::Atmosphere* a = new (a_bytes) w::Atmosphere;
    const w::Atmosphere* b = new (b_bytes) w::Atmosphere;
    JAGE_CHECK(w::cached_tables(*a) == w::cached_tables(*b));
}

JAGE_TEST(sky, the_eight_most_recent_atmospheres_remain_ready) {
    w::Sky sky;
    sky.turbidity = 1.7123f;
    const w::Atmosphere first = w::atmosphere_of(sky, w::ResolvedWeather{});
    const auto oldest = w::cached_tables(first);
    for (std::uint32_t i = 1; i < 8; ++i) {
        sky.turbidity = 1.7123f + static_cast<float>(i) * 0.0731f;
        (void)w::cached_tables(w::atmosphere_of(sky, w::ResolvedWeather{}));
    }
    JAGE_CHECK(w::ready_tables(first) == oldest);
}

// Acceptance: Sky.aerosol_anisotropy is the haze's forward scattering: its default reaches the tables as the field's 0.8f, and a lower
// value dims the sky beside the sun and lifts it away from the sun.
JAGE_TEST(sky, the_aerosol_anisotropy_narrows_or_widens_the_glow_around_the_sun) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    w::Sky sky;
    sky.sun_peak_elevation = 50;
    w::Weather we;
    we.preset = w::WeatherPreset::Custom;
    we.fog_density = 0.00002f;
    const w::ResolvedWeather r = w::resolve(we, 0, 30);
    JAGE_CHECK(w::atmosphere_of(sky, r).mie_g == static_cast<double>(0.8f));
    const w::Vec3 sun = w::sun_direction(sky, 17.547);
    // 3 degrees beside the sun at its height, and 90 degrees round from it, 3 degrees up
    const float c3 = std::cos(3.0f * 3.14159265f / 180.0f), s3 = std::sin(3.0f * 3.14159265f / 180.0f);
    const float hl = std::sqrt(sun.x * sun.x + sun.z * sun.z);
    const w::Vec3 beside{(sun.x * c3 - sun.z * s3), sun.y, (sun.z * c3 + sun.x * s3)};
    const w::Vec3 across{-sun.z / hl * std::cos(0.0524f), std::sin(0.0524f), sun.x / hl * std::cos(0.0524f)};
    double at[2][2] = {};
    int k = 0;
    for (const float g : {0.8f, 0.5f}) {
        sky.aerosol_anisotropy = g;
        const auto t = w::cached_tables(w::atmosphere_of(sky, r));
        const w::Vec3 a = w::sky_luminance(*t, 2, beside, sun, sky.sun_illuminance), b = w::sky_luminance(*t, 2, across, sun, sky.sun_illuminance);
        at[k][0] = 0.2126 * static_cast<double>(a.x) + 0.7152 * static_cast<double>(a.y) + 0.0722 * static_cast<double>(a.z);
        at[k][1] = 0.2126 * static_cast<double>(b.x) + 0.7152 * static_cast<double>(b.y) + 0.0722 * static_cast<double>(b.z);
        std::printf("    g %.1f: sky 3 degrees beside the sun %.0f cd/m2, 90 degrees round %.0f cd/m2\n", static_cast<double>(g), at[k][0], at[k][1]);
        ++k;
    }
    JAGE_CHECK(at[1][0] < 0.6 * at[0][0] && at[1][1] > at[0][1]);
}

// Bug: the tables' cache keyed on the atmosphere's bytes, padding included, so an equal atmosphere built on another stack missed it and the
// frame thread built the tables again (82 ms on one worker)
JAGE_TEST(sky, an_equal_atmosphere_hits_the_tables_cache_whatever_its_padding_holds) {
    alignas(jage::weather::Atmosphere) unsigned char one[sizeof(jage::weather::Atmosphere)], two[sizeof(jage::weather::Atmosphere)];
    std::memset(one, 0xAB, sizeof one);
    std::memset(two, 0x5C, sizeof two);
    auto* a = new (one) jage::weather::Atmosphere;
    auto* b = new (two) jage::weather::Atmosphere;
    a->fog_layer = b->fog_layer = 4e-5;
    JAGE_CHECK(std::memcmp(one, two, sizeof one) != 0);
    JAGE_CHECK(jage::weather::cached_tables(*a).get() == jage::weather::cached_tables(*b).get());
}

namespace {

class WeatherStdoutFile {
public:
    explicit WeatherStdoutFile(std::string path) : path_(std::move(path)) {
        std::fflush(stdout);
#if defined(_WIN32)
        int fd = -1;
        if (::_sopen_s(&fd, path_.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0) return;
        saved_ = ::_dup(::_fileno(stdout));
        (void)::_dup2(fd, ::_fileno(stdout));
        (void)::_close(fd);
#else
        const int fd = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) return;
        saved_ = ::dup(::fileno(stdout));
        (void)::dup2(fd, ::fileno(stdout));
        (void)::close(fd);
#endif
    }
    ~WeatherStdoutFile() { restore(); }
    WeatherStdoutFile(const WeatherStdoutFile&) = delete;
    WeatherStdoutFile& operator=(const WeatherStdoutFile&) = delete;
    void restore() {
        if (saved_ < 0) return;
        std::fflush(stdout);
#if defined(_WIN32)
        (void)::_dup2(saved_, ::_fileno(stdout));
        (void)::_close(saved_);
#else
        (void)::dup2(saved_, ::fileno(stdout));
        (void)::close(saved_);
#endif
        saved_ = -1;
    }

private:
    std::string path_;
    int saved_ = -1;
};

}  // namespace

// Acceptance: jage weather sky prints directional light_intensity and light_color that recover ground_illuminance_lux within 0.1%.
JAGE_TEST(sky, sky_command_prints_directional_light_intensity_and_color_matching_ground_illuminance) {
    const jage::core::Command* cmd = jage::core::find_command("weather");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return;
    const jage::test::TempDir tmp("weather-sky-cli");
    const std::string out_path = jage::platform::join(tmp.path(), "sky.json");
    const auto run_sky = [&](std::initializer_list<std::string_view> args, jage::core::json::Value& doc) {
        std::vector<std::string_view> argv(args);
        int rc = -1;
        {
            WeatherStdoutFile cap(out_path);
            rc = cmd->fn(argv);
        }
        std::string text;
        jage::core::json::ParseError perr;
        const bool ok = rc == 0 && jage::platform::read_text(out_path, text) && jage::core::json::parse(text, doc, perr) && doc.type() == jage::core::json::Type::Object;
        if (!ok) std::printf("    weather sky failed: rc=%d text=%s\n", rc, text.c_str());
        return ok;
    };
    const auto check_height = [&](const char* peak_deg) {
        jage::core::json::Value doc;
        JAGE_CHECK(run_sky({"sky", "--hour", "12", "--peak", peak_deg}, doc));
        const auto* li = doc.find("light_intensity");
        const auto* lc = doc.find("light_color");
        const auto* sun = doc.find("sun");
        const auto* direct = doc.find("ground_illuminance_lux");
        JAGE_CHECK(li != nullptr && li->is_number() && lc != nullptr && lc->type() == jage::core::json::Type::Array && lc->as_array().size() == 3 &&
                   sun != nullptr && sun->type() == jage::core::json::Type::Array && sun->as_array().size() == 3 && direct != nullptr && direct->is_number());
        if (li == nullptr || lc == nullptr || sun == nullptr || direct == nullptr) return;
        const double intensity = li->as_double();
        const double r = lc->as_array()[0].as_double(), g = lc->as_array()[1].as_double(), b = lc->as_array()[2].as_double();
        const double sun_y = sun->as_array()[1].as_double();
        const double expected = direct->as_double();
        const double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
        const double recovered = intensity * lum * sun_y;
        const double peak = std::max(r, std::max(g, b));
        std::printf("    peak=%s deg: light_intensity=%.1f light_color=[%.3f,%.3f,%.3f] normal=%.1f ground=%.1f recovered=%.1f\n",
                    peak_deg, intensity, r, g, b, intensity * lum, expected, recovered);
        JAGE_CHECK(intensity > 0.0 && expected > 0.0 && std::fabs(peak - 1.0) < 1e-5);
        JAGE_CHECK(std::fabs(recovered - expected) <= 0.001 * expected);
        JAGE_CHECK(intensity > expected / sun_y);
    };
    check_height("21");
    check_height("32");
    jage::core::json::Value place;
    JAGE_CHECK(run_sky({"sky", "--latitude", "47.3", "--day-of-year", "172", "--north-degrees", "90", "--mirror-east", "--hour", "6"}, place));
    JAGE_CHECK(place.find("sunrise") != nullptr && std::abs(place.find("sunrise")->as_double() - 4.130512) < 0.0001 &&
               place.find("sun")->as_array()[2].as_double() < -0.91 && place.find("sunset")->as_double() > 19.86);
    JAGE_CHECK(run_sky({"sky", "--latitude", "90", "--day-of-year", "355"}, place));
    JAGE_CHECK(place.find("daylight") != nullptr && place.find("daylight")->as_string() == "polar_night" &&
               place.find("noon_height")->as_double() < -23 && place.find("sunrise")->as_double() == -1 && place.find("sunset")->as_double() == -1);
    jage::core::json::Value night;
    JAGE_CHECK(run_sky({"sky", "--hour", "0"}, night));
    const auto* nli = night.find("light_intensity");
    const auto* nlc = night.find("light_color");
    JAGE_CHECK(nli != nullptr && nli->is_number() && nli->as_double() == 0.0 && nlc != nullptr && nlc->type() == jage::core::json::Type::Array && nlc->as_array().size() == 3);
}

// Acceptance (manual 38, "The moon apart from its light"): `jage weather sky` names the disc and the share, the sky's zenith falls by the
// share, and the light on the ground and from the sky onto it stay.
JAGE_TEST(sky, sky_command_names_the_moons_disc_and_its_share_of_the_sky) {
    const jage::core::Command* cmd = jage::core::find_command("weather");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return;
    const jage::test::TempDir tmp("weather-sky-moon-cli");
    const std::string out_path = jage::platform::join(tmp.path(), "sky.json");
    const auto run_sky = [&](std::initializer_list<std::string_view> args, jage::core::json::Value& doc) {
        std::vector<std::string_view> argv(args);
        int rc = -1;
        {
            WeatherStdoutFile cap(out_path);
            rc = cmd->fn(argv);
        }
        std::string text;
        jage::core::json::ParseError perr;
        return rc == 0 && jage::platform::read_text(out_path, text) && jage::core::json::parse(text, doc, perr) && doc.type() == jage::core::json::Type::Object;
    };
    const auto number = [](const jage::core::json::Value& doc, const char* key) { const auto* v = doc.find(key); return v != nullptr && v->is_number() ? v->as_double() : -1.0; };
    const auto green = [](const jage::core::json::Value& doc, const char* key) {
        const auto* v = doc.find(key);
        return v != nullptr && v->type() == jage::core::json::Type::Array && v->as_array().size() == 3 ? v->as_array()[1].as_double() : -1.0;
    };
    jage::core::json::Value plain, apart;
    JAGE_CHECK(run_sky({"sky", "--hour", "0", "--ev100", "-4"}, plain));
    JAGE_CHECK(run_sky({"sky", "--hour", "0", "--ev100", "-4", "--moon-sky", "0.25", "--moon-disc-white", "0.5", "--moon-diameter", "1"}, apart));
    std::printf("    midnight, full moon: zenith %.4g and %.4g cd/m2, haze %.4g and %.4g, sky on the ground %.5f and %.5f lux, moon %.5f and %.5f lux, disc %.1f and %.4f cd/m2 (%.2f and %.2f degrees)\n",
                green(plain, "zenith_luminance"), green(apart, "zenith_luminance"), green(plain, "horizon_haze"), green(apart, "horizon_haze"), number(plain, "sky_illuminance_lux"),
                number(apart, "sky_illuminance_lux"), number(plain, "moon_illuminance_lux"), number(apart, "moon_illuminance_lux"), number(plain, "moon_disc_luminance"),
                number(apart, "moon_disc_luminance"), number(plain, "moon_angular_diameter_degrees"), number(apart, "moon_angular_diameter_degrees"));
    JAGE_CHECK(number(plain, "moon_sky") == 1.0 && number(apart, "moon_sky") == 0.25);
    JAGE_CHECK(std::fabs(number(plain, "moon_angular_diameter_degrees") - 0.53) < 1e-6 && number(apart, "moon_angular_diameter_degrees") == 1.0);
    JAGE_CHECK(number(plain, "moon_disc_scale") == 1.0 && number(plain, "moon_disc_luminance") > 2500.0 && number(plain, "moon_disc_luminance") < 6500.0);
    // the brightest point at half the white of EV100 -4: 0.5 x 1.2 x 2^-4 cd/m2
    JAGE_CHECK(std::fabs(number(apart, "moon_disc_luminance") / 0.0375 - 1) < 1e-3);
    JAGE_CHECK(green(plain, "zenith_luminance") > 0 && std::fabs(green(apart, "zenith_luminance") / green(plain, "zenith_luminance") / 0.25 - 1) < 1e-3);
    JAGE_CHECK(green(plain, "horizon_haze") > 0 && std::fabs(green(apart, "horizon_haze") / green(plain, "horizon_haze") / 0.25 - 1) < 1e-3);
    JAGE_CHECK(number(plain, "sky_illuminance_lux") > 0 && number(apart, "sky_illuminance_lux") == number(plain, "sky_illuminance_lux"));
    JAGE_CHECK(number(plain, "moon_illuminance_lux") > 0.1 && number(apart, "moon_illuminance_lux") == number(plain, "moon_illuminance_lux"));
    // the moon under the horizon at noon: the share changes nothing of the day
    jage::core::json::Value noon, noon_apart;
    JAGE_CHECK(run_sky({"sky", "--hour", "12"}, noon) && run_sky({"sky", "--hour", "12", "--moon-sky", "0.25"}, noon_apart));
    JAGE_CHECK(green(noon, "zenith_luminance") > 100 && green(noon_apart, "zenith_luminance") == green(noon, "zenith_luminance") && number(noon, "moon_illuminance_lux") == 0.0);
    // a value out of its range is refused
    for (const auto& bad : {std::pair{"--moon-sky", "2"}, std::pair{"--moon-disc", "-1"}, std::pair{"--moon-disc-white", "100"}, std::pair{"--moon-diameter", "30"}}) {
        const std::vector<std::string_view> argv{"sky", bad.first, bad.second};
        int rc = -1;
        {
            WeatherStdoutFile cap(out_path);
            rc = cmd->fn(argv);
        }
        JAGE_CHECK(rc == 2);
    }
}

// Acceptance (manual 38, "The moon apart from its light"): the disc's size and luminance, and a table whose shown sky takes a share
// of the moon while its ambient twin keeps all of it, for the full moon, the new moon and the moon under the horizon.
JAGE_TEST(night_sky, the_moons_disc_and_its_share_of_the_sky_stand_apart_from_its_light) {
    if (!jage::jobs::started()) jage::jobs::start(0);
    constexpr double kPi = 3.14159265358979323846;
    w::Sky sky;
    JAGE_CHECK(w::moon_angular_diameter(sky) == sky.sun_angular_diameter);
    sky.sun_angular_diameter = 0.8f;
    JAGE_CHECK(w::moon_angular_diameter(sky) == 0.8f);
    sky.moon_angular_diameter = 0.518f;
    JAGE_CHECK(w::moon_angular_diameter(sky) == 0.518f);
    sky = w::Sky{};
    // the brightest point over the disc's mean: the maria's 1.25 on a full disc, the sunward limb under the soft edge at a quarter
    const double peak_full = static_cast<double>(w::moon_disc_peak(0)), peak_quarter = static_cast<double>(w::moon_disc_peak(static_cast<float>(kPi / 2)));
    const double peak_crescent = static_cast<double>(w::moon_disc_peak(static_cast<float>(kPi * 0.75)));
    // 0.2149 lux of the full moon over a disc of 0.53 degrees, 6.720e-5 sr
    const double solid = 2 * kPi * (1 - std::cos(0.265 * kPi / 180.0));
    const double full = static_cast<double>(w::moon_disc_luminance(0.2149f, 0.53f, w::moon_disc_peak(0)));
    std::printf("the disc's brightest point over its mean: full %.4f, quarter %.4f, crescent %.4f; the full disc's %.1f cd/m2 (0.2149 lux over %.4g sr)\n", peak_full, peak_quarter, peak_crescent, full, solid);
    JAGE_CHECK(std::fabs(peak_full - 1.25) < 1e-4 && peak_quarter > 4.2 && peak_quarter < 6.6 && peak_crescent > peak_quarter);
    // a night that runs through full shows no step: the disc's mean moves by under 5 percent from 0 to 0.5, 1, 2 and 3 degrees off full
    double before = peak_full;
    for (const double degrees : {0.5, 1.0, 2.0, 3.0}) {
        const double now = static_cast<double>(w::moon_disc_peak(static_cast<float>(degrees * kPi / 180.0)));
        std::printf("    %.1f degrees off full: %.4f, the disc's mean %+.2f%% against the step before\n", degrees, now, (before / now - 1) * 100.0);
        JAGE_CHECK(now >= before && before / now > 0.95);
        before = now;
    }
    JAGE_CHECK(std::fabs(full / (1.25 * 0.2149 / solid) - 1) < 1e-3 && w::moon_disc_luminance(0.2f, 0.0f, 1.25f) == 0.0f);
    // the disc's factor: 1 as it comes, the Sky's own, or what brings the brightest point down to the asked share of white
    JAGE_CHECK(w::moon_disc_scale(sky, 5000.0f) == 1.0f);
    sky.moon_disc = 0.01f;
    JAGE_CHECK(w::moon_disc_scale(sky, 5000.0f) == 0.01f);
    sky.moon_disc_white = 0.5f;
    JAGE_CHECK(std::fabs(w::moon_disc_scale(sky, 5000.0f) / 1e-4f - 1) < 1e-5f && w::moon_disc_scale(sky, 0.1f) == 1.0f && w::moon_disc_scale(sky, 0.0f) == 1.0f);
    sky = w::Sky{};
    sky.moon_disc = std::numeric_limits<float>::quiet_NaN();
    sky.moon_sky = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(w::moon_disc_scale(sky, 1.0f) == 1.0f && w::moon_sky_share(sky) == 1.0f);
    sky.moon_sky = 3;
    JAGE_CHECK(w::moon_sky_share(sky) == 1.0f);
    sky.moon_sky = -1;
    JAGE_CHECK(w::moon_sky_share(sky) == 0.0f);
    sky = w::Sky{};
    const auto t = w::cached_tables(w::atmosphere_of(sky, w::ResolvedWeather{}));
    const auto same = [](const std::vector<w::Vec3>& a, const std::vector<w::Vec3>& b) { return a.size() == b.size() && !a.empty() && std::memcmp(a.data(), b.data(), a.size() * sizeof(w::Vec3)) == 0; };
    const auto zenith = [](const std::vector<w::Vec3>& v) { return static_cast<double>(v[0].y); };
    // full moon at midnight, a quarter moon at 21:00, the new moon at noon, and the full moon under the horizon at noon
    struct Case { const char* name; float phase; double hour; bool lit; };
    for (const Case& c : {Case{"full", 0.5f, 0.0, true}, Case{"quarter", 0.25f, 21.0, true}, Case{"new", 0.0f, 12.0, true}, Case{"under the horizon", 0.5f, 12.0, false}}) {
        sky.moon_phase = c.phase;
        const w::Vec3 sun = w::sun_direction(sky, c.hour), moon = w::moon_direction(sky, c.hour);
        const float lux = sky.moon_illuminance * w::moon_brightness(w::moon_phase_angle(sun, moon));
        const w::SkyViewAmbient whole{sky.sun_illuminance, lux};
        const w::SkyView plain = w::build_sky_view(*t, 2, sun, sky.sun_illuminance, moon, lux, {}, sky.airglow);
        const w::SkyView quarter_share = w::build_sky_view(*t, 2, sun, sky.sun_illuminance, moon, lux * 0.25f, {}, sky.airglow, &whole);
        const w::SkyView no_share = w::build_sky_view(*t, 2, sun, sky.sun_illuminance, moon, 0.0f, {}, sky.airglow, &whole);
        const w::SkyView dark = w::build_sky_view(*t, 2, sun, sky.sun_illuminance, moon, 0.0f, {}, sky.airglow);
        const w::SkyView shared = w::build_sky_view(*t, 2, sun, sky.sun_illuminance, moon, lux * 0.25f, {}, sky.airglow);
        const double moon_part = zenith(plain.luminance) - zenith(dark.luminance), shown_part = zenith(quarter_share.luminance) - zenith(dark.luminance);
        std::printf("%s moon at %.0f:00 (%.4f lux above the air, %.1f degrees up): zenith %.4g cd/m2, with a quarter of the moon %.4g, without it %.4g; the ambient twin %.4g\n", c.name, c.hour,
                    static_cast<double>(lux), std::asin(static_cast<double>(moon.y)) * 180.0 / kPi, zenith(plain.luminance), zenith(quarter_share.luminance), zenith(no_share.luminance), zenith(quarter_share.ambient));
        JAGE_CHECK(plain.ambient.empty());
        // the ambient twin is the table of the whole moon, whatever share the sky shows; the shown one is the table of that share
        JAGE_CHECK(same(quarter_share.ambient, plain.luminance) && same(no_share.ambient, plain.luminance));
        JAGE_CHECK(same(quarter_share.luminance, shared.luminance) && same(quarter_share.air, shared.air));
        JAGE_CHECK(zenith(no_share.luminance) == zenith(dark.luminance));
        if (c.lit && sun.y < -0.3f) JAGE_CHECK(moon_part > 0 && std::fabs(shown_part / moon_part / 0.25 - 1) < 1e-3);
        if (!c.lit) JAGE_CHECK(same(quarter_share.luminance, plain.luminance));
        // the build on the pool gives the same bits
        std::unique_ptr<w::SkyViewBuild> build = w::start_sky_view(t, 2, sun, sky.sun_illuminance, moon, lux * 0.25f, {}, sky.airglow, &whole);
        w::submit_sky_view(*build, w::AtmosphereTables::kViewH);
        jage::jobs::wait(build->done);
        JAGE_CHECK(build->ready() && same(build->view.luminance, quarter_share.luminance) && same(build->view.ambient, quarter_share.ambient));
    }
}

// Acceptance (manual 38, "Wetness"): a minute of rain soaks what stands in the open, the puddles fill and dry slower, the sun dries faster
// than the shade, what dries never stays wet; every level within half a percent of the law's own solution.
JAGE_TEST(wetness, a_minute_of_rain_soaks_the_ground_and_the_sun_and_the_wind_dry_it) {
    constexpr double kDt = 1.0 / 30.0;
    const w::Weather any;
    const auto run = [&](w::Wetness wet, const w::ResolvedWeather& weather, float sun, double seconds) {
        for (int i = 0; i < static_cast<int>(seconds / kDt + 0.5); ++i) wet = w::wetness_step(wet, weather, sun, static_cast<float>(kDt));
        return wet;
    };
    const auto law = [](double from, double gain, double loss, double seconds) { const double end = gain / (gain + loss); return end + (from - end) * std::exp(-(gain + loss) * seconds); };
    for (const w::WeatherPreset preset : {w::WeatherPreset::Rain, w::WeatherPreset::Storm}) {
        const w::ResolvedWeather r = w::preset_weather(preset, any);
        const double rain = static_cast<double>(r.rain), dry = 1.0 / 1800 + static_cast<double>(r.wind_speed) / 7200;
        const w::Wetness wet = run({}, r, 0, 60), rest = run({}, r, 0, 1200), settled = w::wetness_settled({}, r, 0);
        std::printf("    rain %.1f, wind %.0f m/s: after a minute film %.4f (law %.4f), puddles %.4f (law %.4f); settled %.4f and %.4f\n", rain, static_cast<double>(r.wind_speed), static_cast<double>(wet.level),
                    law(0, 0.1 * rain, dry, 60), static_cast<double>(wet.water), law(0, 0.02 * rain, dry / 4, 60), static_cast<double>(settled.level), static_cast<double>(settled.water));
        JAGE_CHECK(std::fabs(static_cast<double>(wet.level) - law(0, 0.1 * rain, dry, 60)) < 0.005 && wet.level > 0.9f);
        JAGE_CHECK(std::fabs(static_cast<double>(wet.water) - law(0, 0.02 * rain, dry / 4, 60)) < 0.005 && wet.water < wet.level);
        JAGE_CHECK(std::fabs(rest.level - settled.level) < 0.005f && std::fabs(rest.water - settled.water) < 0.005f);
    }
    // ten minutes after the rain, in the shade and under the sun
    const w::ResolvedWeather clear = w::preset_weather(w::WeatherPreset::Clear, any);
    const double still = 1.0 / 1800 + static_cast<double>(clear.wind_speed) / 7200;
    const w::Wetness soaked{.level = 1, .water = 1};
    const w::Wetness shade = run(soaked, clear, 0, 600), sun = run(soaked, clear, 1, 600);
    std::printf("    ten minutes later: %.4f in the shade, %.4f in the sun, the puddles %.4f and %.4f\n", static_cast<double>(shade.level), static_cast<double>(sun.level), static_cast<double>(shade.water), static_cast<double>(sun.water));
    JAGE_CHECK(std::fabs(static_cast<double>(shade.level) - std::exp(-still * 600)) < 0.005 && std::fabs(static_cast<double>(sun.level) - std::exp(-(still + 1.0 / 600) * 600)) < 0.005);
    JAGE_CHECK(sun.level < shade.level && sun.water < shade.water && sun.water > sun.level);
    // it ends dry, unless nothing dries
    const w::Wetness end = run(soaked, clear, 1, 4 * 3600), kept = run({.level = 0.5f, .water = 0.5f, .drying = 0}, clear, 1, 600);
    JAGE_CHECK(end.level == 0 && end.water == 0 && kept.level == 0.5f && kept.water == 0.5f);
}

// Acceptance: the system moves the world's wetness and a zone's own, each by the weather over it, and allocates nothing in a step.
JAGE_TEST(wetness, a_zone_keeps_its_own_and_a_step_allocates_nothing) {
    ecs::World world;
    const ecs::Entity zone = zone_world(world);  // rain 0.8 in the zone, none outside
    const ecs::Entity ground = world.create<w::Wetness>();
    JAGE_CHECK(world.add(zone, ecs::type_id<w::Wetness>()));
    *world.get<w::Wetness>(ground) = {.level = 0.5f, .water = 0.5f};
    ecs::Entity found{};
    JAGE_CHECK(w::find_wetness(world, &found) != nullptr && found == ground);
    w::WetnessStepper stepper;
    stepper.step(world, 0, 30, 1.0f / 30.0f);
    jage::test_alloc::start();
    for (std::uint64_t step = 1; step < 1800; ++step) stepper.step(world, step, 30, 1.0f / 30.0f);
    const jage::test_alloc::Allocations a = jage::test_alloc::stop();
    const w::Wetness out = *world.get_read<w::Wetness>(ground), in = *world.get_read<w::Wetness>(zone);
    std::printf("    a minute: the world's film %.4f, the zone's %.4f, %llu allocations\n", static_cast<double>(out.level), static_cast<double>(in.level), static_cast<unsigned long long>(a.thread_count));
    JAGE_CHECK(out.level < 0.5f && out.level > 0.4f && in.level > 0.9f && in.water > out.water);
    if (jage::test_alloc::counts()) JAGE_CHECK(a.thread_count == 0);
    else std::printf("    allocations not counted: %s\n", jage::test_alloc::not_counted());
}

// Acceptance (manual 38, "The rain's drops"): the rain takes the light a rain of its rate is measured to take, its drops are as many and as fast as measured
JAGE_TEST(rain_measures, the_drops_and_the_light_they_take_meet_the_published_rain) {
    // per kilometre at a rate in mm an hour: the visibility codes of ITU-R P.1817-1, clear air's share taken off
    struct Row { double rate, taken, within; };
    for (const Row& r : {Row{2.5, 0.33, 0.05}, Row{12.5, 0.93, 0.05}, Row{25, 1.46, 0.06}, Row{100, 4.08, 0.2}}) {
        const double per_km = 1000 * w::rain_extinction(r.rate / w::kHeaviestRain);
        std::printf("    %.1f mm/h take %.2f a kilometre, measured %.2f\n", r.rate, per_km, r.taken);
        JAGE_CHECK(std::fabs(per_km / r.taken - 1) < r.within);
    }
    // Gunn and Kinzer 1949: 4.03 m/s at 1 mm, 6.49 at 2 mm, 8.06 at 3 mm
    JAGE_CHECK(std::fabs(w::drop_fall(1) / 4.03 - 1) < 0.02 && std::fabs(w::drop_fall(2) / 6.49 - 1) < 0.02 && std::fabs(w::drop_fall(3) / 8.06 - 1) < 0.02);
    // the light of the drops counted by their size is the light the rain takes
    for (const double rain : {0.05, 0.5, 1.0}) {
        double area = 0;
        for (double mm = 0.005; mm < 12; mm += 0.01) area += (w::drops_over(rain, mm - 0.005) - w::drops_over(rain, mm + 0.005)) * 0.25 * 3.14159265 * mm * mm * 1e-6;
        std::printf("    rain %.2f: %.0f drops a cubic metre over 1 mm, their area %.3e a metre, taken %.3e\n", rain, w::drops_over(rain, 1), area, w::rain_extinction(rain));
        JAGE_CHECK(std::fabs(area / w::rain_extinction(rain) - 1) < 0.005);
    }
    JAGE_CHECK(w::rain_extinction(0) == 0 && w::drops_over(0, 1) == 0);
}

namespace {
w::CloudSky shower_sky(float cover, float rain) {
    w::Weather we;
    we.preset = w::WeatherPreset::Custom;
    we.cloud_coverage = cover;
    we.rain = rain;
    we.wind_speed = 10;
    we.wind_direction = 90;
    return {w::preset_weather(we.preset, we), {}, {0, 0}};
}
float rain_of(const w::CloudSky& sky, double x, double z) {
    const w::Vec3 at{static_cast<float>(x), 0, static_cast<float>(z)};
    return w::rain_here(sky, w::blend_zones(sky.weather, sky.zones, at), at);
}
}  // namespace

// Acceptance (manual 38, "Rain from the clouds"): a broken sky rains under its large clouds alone, more of the ground the more it closes, all of it
// from a cover of 0.9; a shower thins out over tens of metres and moves with its cloud
JAGE_TEST(rain_showers, a_broken_sky_rains_under_its_large_clouds_and_a_closed_one_everywhere) {
    double before = 0;
    for (const float cover : {0.4f, 0.5f, 0.6f, 0.7f, 0.8f}) {
        const w::CloudSky sky = shower_sky(cover, 1);
        int wet = 0, whole = 0, dry_cloudless = 0, all = 0;
        double steepest = 0;
        for (int k = 0; k < 120; ++k)
            for (int i = 0; i < 120; ++i) {
                const double x = i * 260.0, z = k * 260.0;
                const float here = rain_of(sky, x, z), beside = rain_of(sky, x + 1, z);
                JAGE_CHECK(here >= 0 && here <= 1);
                steepest = std::max(steepest, static_cast<double>(std::fabs(here - beside)));
                ++all;
                wet += here > 0.05f ? 1 : 0;
                whole += here > 0.6f ? 1 : 0;
                dry_cloudless += here == 0 ? 1 : 0;
            }
        const double share = static_cast<double>(wet) / all;
        std::printf("    cover %.1f: rain on %.3f of the ground, heavy on %.3f, none on %.3f, at most %.4f a metre\n", static_cast<double>(cover), share, static_cast<double>(whole) / all,
                    static_cast<double>(dry_cloudless) / all, steepest);
        JAGE_CHECK(share > before && whole > 0 && steepest < 0.03);
        before = share;
    }
    for (const float cover : {0.9f, 0.95f, 1.0f}) {
        const w::CloudSky sky = shower_sky(cover, 0.7f);
        JAGE_CHECK(w::rain_even(sky.weather) == 0.7f);
        for (int i = 0; i < 400; ++i) JAGE_CHECK(rain_of(sky, i * 731.0, i * -413.0) == 0.7f);
    }
    // an hour later the same shower stands an hour of the wind further
    const w::CloudSky now = shower_sky(0.5f, 1);
    w::CloudSky later = now;
    later.drift[0] = -36000;
    int alike = 0;
    for (int i = 0; i < 400; ++i) alike += std::fabs(rain_of(now, i * 97.0, 500) - rain_of(later, i * 97.0 + 36000, 500)) < 0.02f ? 1 : 0;
    std::printf("    of 400 places %d hold the shower that came with the wind\n", alike);
    JAGE_CHECK(alike == 400);
}

// Acceptance: rain asked for where no cloud can give it falls everywhere, with a warning's worth of an answer; so does a zone's and a file's from before
JAGE_TEST(rain_showers, rain_no_cloud_can_give_falls_everywhere) {
    w::Weather we;
    we.preset = w::WeatherPreset::Custom;
    we.rain = 0.8f;
    for (const float cover : {0.0f, 0.1f, 0.25f}) {
        we.cloud_coverage = cover;
        const w::CloudSky sky{w::preset_weather(we.preset, we), {}, {0, 0}};
        JAGE_CHECK(sky.weather.rain_from_clouds == 0 && rain_of(sky, 1234, 5678) == 0.8f && w::rain_wants_clouds(we, sky.weather));
    }
    we.cloud_coverage = 0.5f;
    JAGE_CHECK(!w::rain_wants_clouds(we, w::preset_weather(we.preset, we)) && w::preset_weather(we.preset, we).rain_from_clouds == 0.8f);
    we.rain_source = w::RainSource::Everywhere;
    JAGE_CHECK(!w::rain_wants_clouds(we, w::preset_weather(we.preset, we)) && w::preset_weather(we.preset, we).rain_from_clouds == 0);
    // a zone rains over its whole box, and a dry one keeps the showers out
    ecs::World world;
    const ecs::Entity weather = world.create<w::Weather>(), region = world.create<w::WeatherZone, jage::scene::Transform>();
    *world.get<w::Weather>(weather) = {.preset = w::WeatherPreset::Custom, .cloud_coverage = 0.5f, .rain = 1};
    auto& zone = *world.get<w::WeatherZone>(region);
    zone.preset = w::WeatherPreset::Custom;
    zone.cloud_coverage = 0.5f;
    zone.size = {60000, 8000, 60000};
    zone.blend = 10;
    for (const float rain : {0.6f, 0.0f}) {
        zone.rain = rain;
        const std::vector<w::ResolvedZone> zones = w::zones_at(world, 0, 60, false);
        const w::CloudSky sky{w::resolve(world, 0, 60), zones, {0, 0}};
        for (int i = 0; i < 200; ++i) JAGE_CHECK(std::fabs(rain_of(sky, i * 143.0 - 14000, i * 97.0 - 9000) - rain) < 1e-6f);
    }
}

// Acceptance: the ground a shower passes is wet under it, dries behind it by its own rule and stays dry before it; the world's wetness holds both grounds
JAGE_TEST(rain_showers, the_ground_dries_behind_a_shower) {
    const w::CloudSky sky = shower_sky(0.45f, 1);
    w::Wetness wet;
    for (int i = 0; i < 60 * 60; ++i) wet = w::wetness_step(wet, sky.weather, 0.5f, 1.0f);
    std::printf("    an hour of showers: under them %.2f, between them %.2f less\n", static_cast<double>(wet.level), static_cast<double>(wet.level_gap));
    JAGE_CHECK(wet.level > 0.95f && wet.level_gap == wet.level && wet.shower_falls && wet.shower_rain == 1 && wet.shower_coverage == 0.45f);
    const w::RainTrail trail = w::trail_of(wet, sky, 0.5f);
    double under = 0, beside = 0;
    int soaked = 0, drier = 0;
    for (int k = 0; k < 60; ++k)
        for (int i = 0; i < 60; ++i) {
            const double x = i * 400.0, z = k * 400.0;
            const std::array<float, 2> left = w::rain_trail(sky, trail, x, 0, z);
            JAGE_CHECK(left[0] >= 0 && left[0] <= 1 && left[1] <= left[0] + 0.5f);
            if (rain_of(sky, x, z) > 0.7f) { under += static_cast<double>(left[0]); ++soaked; }
            else if (rain_of(sky, x, z) == 0) { beside += static_cast<double>(left[0]); ++drier; }
        }
    std::printf("    under a shower %.2f of its wet, beside them %.2f (%d and %d places)\n", under / soaked, beside / drier, soaked, drier);
    JAGE_CHECK(soaked > 20 && under / soaked > 0.7 && beside / drier < 0.75 * under / soaked);
    // once the sky closes both grounds become one again
    w::ResolvedWeather closed = sky.weather;
    closed.cloud_coverage = 1;
    for (int i = 0; i < 600; ++i) wet = w::wetness_step(wet, closed, 0, 1.0f);
    JAGE_CHECK(wet.level_gap == 0 && wet.water_gap == 0 && wet.shower_rain == 0 && !wet.shower_falls);
}

namespace {
struct WetPlaces {
    static constexpr int kAcross = 24;
    std::vector<double> film;  // of places 700 m apart
};
WetPlaces wet_places(const w::Wetness& wet, const w::CloudSky& sky) {
    WetPlaces p;
    const w::RainTrail trail = w::trail_of(wet, sky, 0);
    for (int k = 0; k < WetPlaces::kAcross * WetPlaces::kAcross; ++k)
        p.film.push_back(static_cast<double>(wet.level - wet.level_gap * (1 - w::rain_trail(sky, trail, (k % WetPlaces::kAcross) * 700.0, 0, (k / WetPlaces::kAcross) * 700.0)[0])));
    return p;
}
}  // namespace

// Acceptance (bug): the wet a shower left goes as fast as the ground dries, also while the weather changes to a clear sky; from its end on the wet places stand
// still, in the same places for a world that was sent the components alone; new showers wet the ground without a jump
JAGE_TEST(rain_showers, a_shower_that_ends_leaves_its_wet_ground_where_it_stood) {
    ecs::World world, joined;
    const ecs::Entity weather = world.create<w::Weather>(), ground = world.create<w::Wetness>();
    w::Weather& we = *world.get<w::Weather>(weather);
    we.preset = we.target = w::WeatherPreset::Custom;
    we.cloud_coverage = 0.45f;
    we.wind_speed = 10;
    we.wind_direction = 90;
    we.rain = 1;
    w::WetnessStepper stepper;
    constexpr std::uint64_t kEnds = 1200;
    std::uint64_t step = 0;
    const auto run = [&](std::uint64_t to) { for (; step < to; ++step) stepper.step(world, step, 1, 1.0f); };
    const auto places = [&](ecs::World& of, ecs::Entity wet) {
        const w::CloudMoment now = w::cloud_moment(of, step, 1);
        return wet_places(*of.get_read<w::Wetness>(wet), now.sky());
    };
    run(kEnds);
    we.target = w::WeatherPreset::Clear;
    we.transition_start = kEnds;
    we.transition_seconds = 20;
    WetPlaces before = places(world, ground);
    // while it still rains the showers go on with the wind, so the whole ground's wet is what counts
    const auto mean = [](const WetPlaces& p) { double sum = 0; for (const double f : p.film) sum += f; return sum / static_cast<double>(p.film.size()); };
    const double wet_then = mean(before);
    run(kEnds + 21);
    WetPlaces after = places(world, ground);
    const w::Wetness ended = *world.get_read<w::Wetness>(ground);
    std::printf("    the ground's film %.3f under showers, %.3f after 20 s of change to a clear sky\n", wet_then, mean(after));
    JAGE_CHECK(wet_then > 0.15 && mean(after) > 0.9 * wet_then && !ended.shower_falls && ended.shower_rain > 0.9f && ended.level_gap > 0.5f);
    double most = 0;
    for (int minute = 0; minute < 5; ++minute) {
        before = after;
        const w::Wetness from = *world.get_read<w::Wetness>(ground);
        run(step + 60);
        after = places(world, ground);
        const double dried = static_cast<double>(world.get_read<w::Wetness>(ground)->level / from.level);
        for (std::size_t i = 0; i < after.film.size(); ++i) most = std::max(most, std::fabs(after.film[i] - before.film[i] * dried));
    }
    const w::ResolvedWeather clear = w::cloud_moment(world, step, 1).weather;
    std::printf("    five minutes on, 600 m of wind at %.0f m/s: no place is further than %.4f from what drying leaves of it, the film is at %.3f\n", static_cast<double>(clear.wind_speed), most, mean(after));
    JAGE_CHECK(most < 0.05 && mean(after) > 0.05);
    // a machine that joins now holds the components and nothing else
    const ecs::Entity weather_there = joined.create<w::Weather>(), ground_there = joined.create<w::Wetness>();
    *joined.get<w::Weather>(weather_there) = *world.get_read<w::Weather>(weather);
    if (const w::WeatherWay* way = world.get_read<w::WeatherWay>(weather)) *joined.get<w::WeatherWay>(weather_there) = *way;
    *joined.get<w::Wetness>(ground_there) = *world.get_read<w::Wetness>(ground);
    JAGE_CHECK(places(joined, ground_there).film == after.film);
    // and then it showers again
    we.preset = w::WeatherPreset::Clear;
    we.target = w::WeatherPreset::Custom;
    we.transition_start = step;
    double jump = 0;
    for (int second = 0; second < 300; ++second) {
        before = places(world, ground);
        run(step + 1);
        after = places(world, ground);
        for (std::size_t i = 0; i < after.film.size(); ++i) jump = std::max(jump, before.film[i] - after.film[i]);
    }
    const w::Wetness again = *world.get_read<w::Wetness>(ground);
    std::printf("    new showers: no place loses more than %.3f in a second, five minutes on the film is at %.3f\n", jump, mean(after));
    JAGE_CHECK(jump < 0.1 && again.shower_falls && again.shower_rain == 1 && again.level_gap > 0.3f);
}

// Acceptance (bug): a NaN type builds the map of type 0, and no NaN reaches a float-to-int cast
JAGE_TEST(clouds, a_nan_type_builds_the_map_of_zero) {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const w::WeatherMap a = w::build_weather_map(w::WeatherMapInputs{7, nan}, 0.0, 0.0), b = w::build_weather_map(w::WeatherMapInputs{7, 0.0f}, 0.0, 0.0);
    std::printf("NaN type: map %016llx, type 0 %016llx\n", static_cast<unsigned long long>(a.hash), static_cast<unsigned long long>(b.hash));
    JAGE_CHECK(a.hash == b.hash);
    const w::CloudTypeColumns anchors = w::cloud_type_columns(1500, 1800);
    JAGE_CHECK(w::cloud_type_column(anchors, nan).base == w::cloud_type_column(anchors, 0.0f).base);
}

namespace {
using NoiseClock = std::chrono::steady_clock;
struct NoiseWait {
    NoiseClock::time_point last_progress;
    w::CloudNoiseLoad::Progress previous{};
    bool stalled(w::CloudNoiseLoad::Progress current, NoiseClock::time_point now) {
        if (current.total != previous.total || current.built != previous.built) last_progress = now;
        previous = current;
        return now - last_progress >= std::chrono::seconds(120);
    }
};

bool wait_for_noise(const w::CloudNoiseLoad& load) {
    const auto start = NoiseClock::now();
    NoiseWait wait{start};
    while (!load.done()) {
        if (wait.stalled(load.progress(), NoiseClock::now())) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool done = load.done();
    const auto at = load.progress();
    const auto now = NoiseClock::now();
    std::printf("    noise %s after %.1f s, %zu of %zu planes built, %zu in flight, last progress %.1f s ago, %u workers in pool\n",
                done ? "ready" : "stalled", std::chrono::duration<double>(now - start).count(), at.built, at.total, at.in_flight,
                std::chrono::duration<double>(now - wait.last_progress).count(), jage::jobs::worker_count());
    return done;
}
}  // namespace

JAGE_TEST(clouds, only_two_minutes_without_progress_end_the_noise_wait) {
    using std::chrono::seconds;
    const NoiseClock::time_point start{};
    NoiseWait queued{start}, building{start};
    JAGE_CHECK(queued.stalled({}, start + seconds(120)));
    JAGE_CHECK(!building.stalled({0, 1, 160}, start + seconds(80)));
    JAGE_CHECK(!building.stalled({1, 1, 160}, start + seconds(150)));
    JAGE_CHECK(!building.stalled({1, 1, 160}, start + seconds(269)));
    JAGE_CHECK(building.stalled({1, 1, 160}, start + seconds(270)));
}

// Acceptance (manual 38, "The shape noise"): the load off the frame builds the pinned noise in background jobs, stores it and reads it back
JAGE_TEST(clouds, the_load_off_the_frame_builds_the_same_noise) {
    if (!jage::jobs::started()) jage::jobs::start(4);
    const jage::test::TempDir tmp("weather-cloud-noise-load", false);
    const std::string dir = tmp.path();
    for (int run = 0; run < 2; ++run) {
        w::CloudNoiseLoad load(dir);
        const bool through = wait_for_noise(load);
        JAGE_CHECK(through);
        if (!through) return;
        const w::CloudNoiseLoad::Progress built = load.progress();
        JAGE_CHECK(built.built == built.total && built.in_flight == 0);
        JAGE_CHECK(built.total == (run == 0 ? w::CloudNoise::kSize + w::CloudNoise::kDetailSize : 0u));
        bool cached = run == 0;
        std::shared_ptr<const w::CloudNoise> first = load.noise(cached), second = load.noise(cached);
        JAGE_CHECK(first != nullptr && second != nullptr);
        if (first == nullptr || second == nullptr) return;
        // Bug: the second of two views that waited for one load, asking after the first had gone, got an emptied noise and crashed
        first.reset();
        const w::CloudNoise& n = *second;
        JAGE_CHECK(n.rgba.size() == std::size_t{w::CloudNoise::kSize} * w::CloudNoise::kSize * w::CloudNoise::kSize * 4);
        JAGE_CHECK(cached == (run == 1) && n.hash == w::CloudNoise::kShapeHash && n.detail_hash == w::CloudNoise::kDetailHash && n.quantiles == w::CloudNoise::kQuantiles);
    }
}

// Bug: a sky held six or seven clouds of several kilometres, half of its cloud area in ones over 5 km wide, their outlines straight for more
// than a kilometre, so a heap ended as if cut with a knife. A fair weather sky is many clouds, the fewer the larger, and none runs straight
JAGE_TEST(clouds, a_fair_weather_sky_is_many_small_clouds_with_round_outlines) {
    constexpr int kSide = 480;
    constexpr double kStep = 96;
    for (const std::uint32_t seed : {1u, 5u, 7u}) {
        const auto clouded = [&](double x, double z) { return w::cloud_placement(seed, x, z) > 0.7f; };
        std::vector<std::uint8_t> in, seen(static_cast<std::size_t>(kSide) * kSide, 0);
        for (int i = 0; i < kSide * kSide; ++i) in.push_back(clouded(i % kSide * kStep, i / kSide * kStep) ? 1 : 0);
        const auto of = [&](int x, int z) -> std::size_t { return static_cast<std::size_t>(z) * kSide + static_cast<std::size_t>(x); };
        // each cloud's width, that of a disc of its area
        std::vector<double> widths;
        std::vector<int> edge;
        for (int i = 0; i < kSide * kSide; ++i) {
            if (in[static_cast<std::size_t>(i)] == 0 || seen[static_cast<std::size_t>(i)] != 0) continue;
            int texels = 0;
            edge.assign(1, i);
            seen[static_cast<std::size_t>(i)] = 1;
            while (!edge.empty()) {
                const int x = edge.back() % kSide, z = edge.back() / kSide;
                edge.pop_back();
                ++texels;
                for (int k = 0; k < 4; ++k) {
                    const int nx = x + (k == 0) - (k == 1), nz = z + (k == 2) - (k == 3);
                    if (nx < 0 || nz < 0 || nx >= kSide || nz >= kSide || in[of(nx, nz)] == 0 || seen[of(nx, nz)] != 0) continue;
                    seen[of(nx, nz)] = 1;
                    edge.push_back(nz * kSide + nx);
                }
            }
            widths.push_back(std::sqrt(static_cast<double>(texels) * 1.2732) * kStep);
        }
        std::sort(widths.begin(), widths.end());
        double area = 0, run = 0, half = 0;
        for (const double v : widths) area += v * v;
        for (const double v : widths) {
            run += v * v;
            half = v;
            if (2 * run > area) break;
        }
        int octaves[4] = {};
        for (const double v : widths) octaves[v < 400 ? 0 : v < 800 ? 1 : v < 1600 ? 2 : 3] += v < 200 ? 0 : 1;
        // an outline point stands in a straight stretch where the outline stays within 110 m of its line for 600 m either way
        int outline = 0, straight = 0;
        for (int i = 0; i < kSide * kSide; i += 3) {
            const int x = i % kSide, z = i / kSide;
            if (x < 9 || z < 9 || x > kSide - 10 || z > kSide - 10 || in[of(x, z)] == 0) continue;
            if (in[of(x + 1, z)] != 0 && in[of(x - 1, z)] != 0 && in[of(x, z + 1)] != 0 && in[of(x, z - 1)] != 0) continue;
            double gx = 0, gz = 0;
            for (int k = 0; k < 25; ++k) {
                const double sign = in[of(x + k % 5 - 2, z + k / 5 - 2)] != 0 ? 1.0 : -1.0;
                gx += sign * (k % 5 - 2);
                gz += sign * (k / 5 - 2);
            }
            const double g = std::sqrt(gx * gx + gz * gz);
            if (g < 1) continue;
            ++outline;
            bool line = true;
            for (int k = -3; k <= 3 && line; ++k) {
                const double px = x * kStep - gz / g * 200.0 * k, pz = z * kStep + gx / g * 200.0 * k;
                line = k == 0 || (clouded(px + gx / g * 110.0, pz + gz / g * 110.0) && !clouded(px - gx / g * 110.0, pz - gz / g * 110.0));
            }
            straight += line ? 1 : 0;
        }
        const double share = static_cast<double>(straight) / std::max(outline, 1);
        std::printf("seed %u: %zu clouds over 46 km, half of their area in ones up to %.1f km wide; %d of 200 to 400 m, %d to 800, %d to 1600, %d over; %.4f of the outline straight\n", seed, widths.size(),
                    half / 1000, octaves[0], octaves[1], octaves[2], octaves[3], share);
        JAGE_CHECK(widths.size() > 800 && half < 2500 && octaves[0] > octaves[1] && octaves[1] > octaves[2] && octaves[2] > octaves[3] && octaves[3] > 10);
        JAGE_CHECK(outline > 3000 && share < 0.015);
    }
}

// the relief at a place, which the CPU's sun disc reads, is the tile's texel the sky's shader reads there, bytes apart
JAGE_TEST(clouds, the_layers_relief_at_a_place_is_the_tiles_texel) {
    const std::vector<std::uint8_t> tile = w::layer_relief();
    constexpr std::uint32_t n = w::kLayerReliefSize;
    JAGE_CHECK(tile.size() == std::size_t{n} * n * 4);
    float most = 0;
    for (std::uint32_t y = 0; y < n; y += 3)
        for (std::uint32_t x = 0; x < n; x += 3) {
            const w::LayerRelief at = w::layer_relief_at((static_cast<double>(x) + 0.5) * w::kLayerReliefTile / n - 5 * w::kLayerReliefTile, (static_cast<double>(y) + 0.5) * w::kLayerReliefTile / n);
            const std::uint8_t* t = &tile[(std::size_t{y} * n + x) * 4];
            most = std::max({most, std::fabs(at.lumps - static_cast<float>(t[0]) / 255.0f), std::fabs(at.bumps - static_cast<float>(t[3]) / 255.0f)});
        }
    std::printf("    the relief at a place is off its texel by %.5f at most\n", static_cast<double>(most));
    JAGE_CHECK(most < 0.6f / 255.0f);
}

// Acceptance (manual 38, "The weather map", "The shape noise"): the map and the shape noise the same bytes on one and four workers
// (pinned), the map's placement uniform (a cover c clouds a share c of the plan), the types' columns ordered as their names say.
JAGE_TEST(clouds, the_weather_map_and_the_shape_noise_are_deterministic) {
    const w::WeatherMapInputs in{7, 0.62f};
    w::WeatherMap maps[2];
    w::CloudNoise noise[2];
    double map_ms[2] = {0, 0};
    for (int run = 0; run < 2; ++run) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(run == 0 ? 1 : 4);
        const auto t0 = std::chrono::steady_clock::now();
        maps[run] = w::build_weather_map(in, 12345.0, -6789.0);
        map_ms[run] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        noise[run] = w::build_cloud_noise();
    }
    std::printf("weather map built in %.1f ms on one worker and %.1f on four\n", map_ms[0], map_ms[1]);
    std::printf("weather map %016llx and %016llx, shape noise %016llx and %016llx, built in %.0f ms on one worker and %.0f on four\n",
                static_cast<unsigned long long>(maps[0].hash), static_cast<unsigned long long>(maps[1].hash), static_cast<unsigned long long>(noise[0].hash),
                static_cast<unsigned long long>(noise[1].hash), noise[0].build_ms, noise[1].build_ms);
    JAGE_CHECK(maps[0].hash == maps[1].hash && noise[0].hash == noise[1].hash);
    JAGE_CHECK(maps[0].hash == 0x1a2896dd8e2df132ull);
    JAGE_CHECK(noise[0].hash == 0xc63ad4f8065b0d71ull);
    std::printf("detail noise %016llx and %016llx\n", static_cast<unsigned long long>(noise[0].detail_hash), static_cast<unsigned long long>(noise[1].detail_hash));
    JAGE_CHECK(noise[0].detail_hash == noise[1].detail_hash && noise[0].detail.size() == std::size_t{32} * 32 * 32 * 4);
    JAGE_CHECK(noise[0].hash == w::CloudNoise::kShapeHash && noise[0].detail_hash == w::CloudNoise::kDetailHash && noise[0].detail_hash == 0xd9e650549293b29aull);
    // the map built over frames, 32 rows at a time as the renderer builds a later one, is the same map
    w::WeatherMap pieces = w::start_weather_map(in, 12345.0, -6789.0);
    for (std::uint32_t row = 0; row < w::WeatherMap::kSize; row += 32) w::build_weather_map_rows(in, pieces, row, 32);
    w::finish_weather_map(pieces);
    JAGE_CHECK(pieces.hash == maps[0].hash && pieces.origin[0] == maps[0].origin[0] && pieces.type_max == maps[0].type_max);
    // the placement over 2^16 points 3 km apart: the share above 1 - c is c within 3 points at every quarter
    const w::WeatherMap& m = maps[0];
    std::vector<float> place;
    for (std::uint32_t i = 0; i < 65536; ++i) place.push_back(w::cloud_placement(7, static_cast<double>(i % 256) * 3001.0, static_cast<double>(i / 256) * 2999.0));
    // the world's origin is a place like any other: over 256 seeds its placement spreads as over the plan
    double origin = 0, origin_sq = 0;
    for (std::uint32_t seed = 1; seed <= 256; ++seed) {
        const auto v = static_cast<double>(w::cloud_placement(seed, 0, 0));
        origin += v / 256.0;
        origin_sq += v * v / 256.0;
    }
    const double spread_there = std::sqrt(std::max(origin_sq - origin * origin, 0.0));
    std::printf("placement at the origin over 256 seeds: mean %.3f, deviation %.3f\n", origin, spread_there);
    JAGE_CHECK(std::fabs(origin - 0.5) < 0.08 && spread_there > 0.2);
    // no outline follows an axis: of the reach's slopes over 60 km a ninth lies within 5 degrees of one; and no slope is steeper than the way
    // itself, so a leap by the reach passes no cloud
    double slopes = 0, along = 0, steepest = 0;
    std::vector<float> plan;
    constexpr std::uint32_t kPlan = 401;
    for (std::uint32_t i = 0; i < kPlan * kPlan; ++i) plan.push_back(w::weather_map_texel(in, static_cast<double>(i % kPlan) * 150.0, static_cast<double>(i / kPlan) * 150.0).reach);
    for (std::uint32_t i = 0; i < kPlan * (kPlan - 1); ++i) {
        if (i % kPlan == kPlan - 1) continue;
        const double dx = std::abs(static_cast<double>(plan[i + 1] - plan[i])), dz = std::abs(static_cast<double>(plan[i + kPlan] - plan[i])), slope = std::sqrt(dx * dx + dz * dz);
        slopes += slope;
        steepest = std::max({steepest, dx, dz});
        if (std::min(dx, dz) < 0.0875 * std::max(dx, dz)) along += slope;
    }
    std::printf("the reach: %.3f of the slopes along an axis, the steepest %.1f m over 150\n", along / slopes, steepest);
    JAGE_CHECK(along / slopes > 0.08 && along / slopes < 0.14 && steepest < 150.1);
    for (const float c : {0.25f, 0.5f, 0.75f}) {
        std::size_t above = 0;
        for (const float v : place) above += v > 1.0f - c ? 1u : 0u;
        const double share = static_cast<double>(above) / static_cast<double>(place.size());
        std::printf("cover %.2f: %.3f of the plan\n", static_cast<double>(c), share);
        JAGE_CHECK(std::fabs(share - static_cast<double>(c)) < 0.03);
    }
    // the shape noise's quantiles rise and are the ones the CPU's sun disc holds; the window moves in eighths and a texel of two windows
    // that share it is the same byte
    for (std::size_t q = 1; q < noise[0].quantiles.size(); ++q) JAGE_CHECK(noise[0].quantiles[q] > noise[0].quantiles[q - 1]);
    for (std::size_t q = 0; q < noise[0].quantiles.size(); ++q) std::printf("quantile %zu: %.9g (%a)\n", q, static_cast<double>(noise[0].quantiles[q]), static_cast<double>(noise[0].quantiles[q]));
    JAGE_CHECK(noise[0].quantiles == w::CloudNoise::kQuantiles);
    // the finer cells stand out of the shape, and the mean erosion keeps the cover: a share c of the noise stays clouded
    JAGE_CHECK(w::cloud_noise_shape(0.6f, 0.8f, 0.8f, 0.8f) > w::cloud_noise_shape(0.6f, 0.6f, 0.6f, 0.6f) + 0.1f);
    for (const float c : {0.25f, 0.5f, 0.75f}) {
        const float at = (1.0f - c) * 7.0f;
        const auto q = static_cast<std::size_t>(at);
        const float threshold = noise[0].quantiles[q] + (noise[0].quantiles[q + 1] - noise[0].quantiles[q]) * (at - static_cast<float>(q));
        std::size_t clouded = 0;
        for (std::size_t t = 0; t < noise[0].rgba.size(); t += 4) clouded += w::cloud_density(w::cloud_noise_shape(&noise[0].rgba[t]), 1, c, threshold, 1) > 0.0f ? 1u : 0u;
        const double share = static_cast<double>(clouded) / static_cast<double>(noise[0].rgba.size() / 4);
        std::printf("cover %.2f: %.3f of the noise clouded\n", static_cast<double>(c), share);
        JAGE_CHECK(std::fabs(share - static_cast<double>(c)) < 0.03);
    }
    // the closed deck's mean density over its cells is the one the disc holds without the noise's bytes
    double fill = 0;
    const std::vector<std::uint8_t> cells = w::deck_cells(noise[0]);
    double rolls[2] = {}, roll_sq[2] = {};
    for (std::size_t c = 0; c < cells.size(); c += 4) {
        fill += static_cast<double>(w::deck_fill(static_cast<float>(cells[c]) / 255.0f));
        for (std::size_t k = 0; k < 2; ++k) { const double v = cells[c + 1 + k] / 255.0; rolls[k] += v; roll_sq[k] += v * v; }
    }
    const double texels = static_cast<double>(cells.size() / 4);
    fill /= texels;
    std::printf("the closed deck's cells: %.0f texels, mean density %.6f\n", texels, fill);
    // a deck's rolls and a storm's lobes swing about the middle, so the base neither hangs nor lifts as a whole
    for (int k = 0; k < 2; ++k) {
        const double middle = rolls[k] / texels, spread = std::sqrt(roll_sq[k] / texels - middle * middle);
        std::printf("%s: mean %.3f, deviation %.3f\n", k == 0 ? "rolls" : "lobes", middle, spread);
        JAGE_CHECK(middle > 0.35 && middle < 0.65 && spread > 0.12);
    }
    JAGE_CHECK(std::fabs(fill - static_cast<double>(w::CloudNoise::kDeckFill)) < 1e-4);
    constexpr std::uint32_t kMoved = w::WeatherMap::kSize / 8;
    const w::WeatherMap moved = w::build_weather_map(in, 12345.0 + kMoved * w::WeatherMap::kTexel, -6789.0);
    const std::int64_t dx = moved.origin[0] - m.origin[0];
    JAGE_CHECK(dx == kMoved && moved.origin[1] == m.origin[1]);
    bool same = true;
    for (std::uint32_t r = 0; r < w::WeatherMap::kSize; ++r)
        for (std::uint32_t c = 0; c + kMoved < w::WeatherMap::kSize; ++c)
            for (std::uint32_t k = 0; k < 4; k += k == 1 ? 2 : 1) same = same && moved.rgba[(r * w::WeatherMap::kSize + c) * 4 + k] == m.rgba[(r * w::WeatherMap::kSize + c + kMoved) * 4 + k];
    JAGE_CHECK(same);
    // a texel's bytes are the point's own reach, offset and steepness
    double off = 0;
    for (std::uint32_t t = 0; t < w::WeatherMap::kSize * w::WeatherMap::kSize; t += 1009) {
        const auto at = [&](std::uint32_t k, std::int64_t o) { return (static_cast<double>(o + static_cast<std::int64_t>(k)) + 0.5) * w::WeatherMap::kTexel; };
        const w::WeatherMapTexel p = w::weather_map_texel(in, at(t % w::WeatherMap::kSize, m.origin[0]), at(t / w::WeatherMap::kSize, m.origin[1]));
        const auto metres = [&](std::uint32_t k) { return w::WeatherMap::kFar - static_cast<float>(m.rgba[std::size_t{t} * 4 + k]) / 255.0f * w::WeatherMap::kSpan; };
        off = std::max({off, std::fabs(static_cast<double>(metres(0) - p.reach)), std::fabs(static_cast<double>(metres(2) - p.offset))});
    }
    std::printf("the map's bytes lie %.2f m from the points' own reach and offset at most\n", off);
    JAGE_CHECK(off < 4.6);
    const w::CloudTypeColumns cols = w::cloud_type_columns(1500, 1800);
    JAGE_CHECK(cols[0].base < cols[1].base && cols[1].base < cols[2].base && cols[3].thick > 7000 && cols[2].base + cols[2].thick > 3900);
}

JAGE_TEST(mist, presets_thin_it_and_a_zone_keeps_the_worlds_unless_it_names_its_own) {
    w::Weather we;
    we.mist = 0.8f;
    we.mist_patches = 0.3f;
    we.preset = w::WeatherPreset::Clear;
    JAGE_CHECK(w::resolve(we, 0, 30).mist == 0.8f);
    we.preset = w::WeatherPreset::Custom;
    JAGE_CHECK(w::resolve(we, 0, 30).mist == 0.8f && w::resolve(we, 0, 30).mist_patches == 0.3f);
    float last = 0.8f;
    for (const w::WeatherPreset p : {w::WeatherPreset::Overcast, w::WeatherPreset::Rain, w::WeatherPreset::Storm}) {
        we.preset = p;
        const float m = w::resolve(we, 0, 30).mist;
        JAGE_CHECK(m > 0 && m < last);
        last = m;
    }
    // a transition blends it
    we.preset = w::WeatherPreset::Clear;
    we.target = w::WeatherPreset::Storm;
    we.transition_seconds = 10;
    const float half = w::resolve(we, 150, 30).mist;
    JAGE_CHECK(half < 0.8f && half > last);
    we.transition_seconds = 0;
    w::WeatherZone z;
    z.preset = w::WeatherPreset::Custom;
    JAGE_CHECK(w::zone_weather(z, we, 0, 30).mist == 0.8f && w::zone_weather(z, we, 0, 30).mist_patches == 0.3f);
    // Bug: such a zone took its own preset's share of the world's mist, and a preset made Custom lost its share
    we.preset = w::WeatherPreset::Storm;
    JAGE_CHECK(w::zone_weather(z, we, 0, 30).mist == last);
    w::Weather own = we;
    w::make_custom(own);
    JAGE_CHECK(own.preset == w::WeatherPreset::Custom && w::resolve(own, 0, 30).mist == last);
    we.preset = w::WeatherPreset::Clear;
    z.mist = 0;
    JAGE_CHECK(w::zone_weather(z, we, 0, 30).mist == 0);
    z.mist = 0.5f;
    JAGE_CHECK(w::zone_weather(z, we, 0, 30).mist == 0.5f && w::zone_weather(z, we, 0, 30).mist_patches == 0.8f);
}

// the wind's way grows by no more than the wind blows, through a transition an hour into the day
JAGE_TEST(mist, the_winds_way_has_no_jump_in_a_transition) {
    w::Weather we;
    we.preset = w::WeatherPreset::Clear;
    we.target = w::WeatherPreset::Storm;
    we.transition_seconds = 30;
    we.transition_start = 3600 * 30;
    const float from = w::preset_weather(we.preset, we).wind_speed, to = w::preset_weather(we.target, we).wind_speed;
    std::array<double, 2> before = w::wind_path(we, 3590, 30);
    double least = 1e9, most = 0;
    for (int k = 1; k <= 500; ++k) {
        const std::array<double, 2> now = w::wind_path(we, 3590 + k * 0.1, 30);
        const double speed = std::hypot(now[0] - before[0], now[1] - before[1]) / 0.1;
        least = std::min(least, speed);
        most = std::max(most, speed);
        before = now;
    }
    std::printf("    the wind's way grows by %.2f to %.2f m/s between winds of %.1f and %.1f\n", least, most, static_cast<double>(from), static_cast<double>(to));
    JAGE_CHECK(least > 0.95 * static_cast<double>(from) && most < 1.05 * static_cast<double>(to));
}
