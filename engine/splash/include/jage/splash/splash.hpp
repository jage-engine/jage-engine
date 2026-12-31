#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/schema/schema.hpp"

// source: own, manual 16 "Timing and layout"
namespace jage::splash {

// The foreground and background treatment.
enum class SplashStyle : std::uint8_t { LightOnDark = 0, DarkOnLight = 1 };
// Animation: Static (nothing moves), Dolly (fixed travel), Custom (travel from logo_zoom and background_zoom); JAGE's logo moves in both.
enum class SplashAnimation : std::uint8_t { Static = 0, Dolly = 1, Custom = 2 };
// Draw mode: the engine logo under every logo for the whole sequence, or as its own entry of the list.
enum class SplashDrawMode : std::uint8_t { EngineLogoBelow = 0, AllSequential = 1 };

// One logo entry: an empty `image` is a pause of `duration` seconds; `engine_logo` marks the engine logo's entry.
struct SplashLogo {
    schema::StringId image;        // image path relative to the project folder (PNG, JPEG, TGA)
    float duration = 2.0f;         // seconds, 2 to 10
    bool engine_logo = false;
};

inline constexpr double kEngineSlotHeight = 0.25;
inline constexpr std::array<std::uint8_t, 3> kLightOnDarkBackground = {0x05, 0x07, 0x0a};
inline constexpr std::array<std::uint8_t, 3> kDarkOnLightBackground = {0xf2, 0xf5, 0xf7};

// The project setting (project.json "settings.splash", per-profile overrides in profiles[].settings.splash).
struct SplashSettings {
    bool show_splash = true;
    SplashStyle style = SplashStyle::LightOnDark;
    SplashAnimation animation = SplashAnimation::Dolly;
    float logo_zoom = 1.0f;          // Custom: 0 to 1
    float background_zoom = 1.0f;    // Custom: 0 to 1
    bool show_engine_logo = true;
    float engine_logo_height = static_cast<float>(kEngineSlotHeight);  // fraction of min(W, H), 0.05 to 0.4
    SplashDrawMode draw_mode = SplashDrawMode::EngineLogoBelow;
    schema::Buffer<SplashLogo> logos;
    float overlay_opacity = 1.0f;    // 0 to 1
    schema::Color background_color{kLightOnDarkBackground[0] / 255.0f, kLightOnDarkBackground[1] / 255.0f, kLightOnDarkBackground[2] / 255.0f, 1.0f};
    schema::StringId background_image;     // landscape (and portrait when no portrait image is set)
    schema::StringId background_portrait;  // used when the screen is taller than wide
    bool blur_background = true;
    bool show_progress = true;             // the activity indicator and the progress bar while the load outlasts the logos
    schema::Color progress_color{0.0f, 0.0f, 0.0f, 0.0f};  // indicator, bar and status line; alpha 0: the style's (white on dark, dark on light)
    schema::StringId loading_image;        // the game's loading screen after the logos, scaled to cover; empty: the splash background
    bool loading_text = true;              // the status line under the bar
    bool show_engine_status = true;        // the start's line carries the engine's step words when the game sets none; off: the game's own text only
    schema::StringId loading_font;         // TTF or OTF of the status line, relative to the project; empty: the engine's default font
    bool loading_audio = false;            // the game's audio plays under the splash and the loading screen; off: it waits for the fade
    bool start_status = true;              // the start: a calm status line under the logo while the load outlasts the logos
    bool start_line = true;                // the start: a thin progress line under the logo while the load outlasts the logos
    float minimum_seconds = 0.0f;          // the logos stay at least this long, 0 to 30; 0: the logos' own durations
};

inline constexpr double kMinLogoSeconds = 2.0, kMaxLogoSeconds = 10.0, kDefaultLogoSeconds = kMinLogoSeconds;
inline constexpr double kLogoFadeSeconds = kMinLogoSeconds / 4;
inline constexpr double kFinalFadeSeconds = 30.0 / 60.0;
inline constexpr double kCustomZoomRate = 1.0 / 8;
inline constexpr double kDollyLogoRate = kCustomZoomRate / 2, kDollyBackgroundRate = kDollyLogoRate / 2;
inline constexpr double kEngineSlotWidth = 10.0 / 16;
inline constexpr double kMaxMinimumSeconds = 30.0;     // minimum_seconds' upper bound
inline constexpr double kLoadingFadeSeconds = 0.3;      // the loading screen's linear fade in after the logos
inline constexpr double kIndicatorTurnSeconds = 1.2;   // one turn of the activity indicator
inline constexpr double kLoadingTrackAlpha = 0.25;     // the bar's empty track and the indicator's ring at rest
inline constexpr double kLoadingLine = 0.88;           // the bar's centre from the top, as a fraction of H
inline constexpr double kStartGap = 0.04;              // first start: from the logo's bottom to the first part under it, times m
inline constexpr double kStartLineWidth = 0.16;        // the thin line's width, times m
inline constexpr double kStartLineHeight = 0.0022;     // the thin line's height, times m (1 pixel at least)
inline constexpr double kStartTextHeight = 0.02;       // the calm status line's height, times m (9 pixels at least)
inline constexpr double kStartTextAlpha = 0.6;         // the calm status line's opacity
inline constexpr double kStartLineAlpha = 0.75;        // the thin line's filled part; its track is kLoadingTrackAlpha of it
inline constexpr double kStartLineEaseSeconds = 0.8;   // the thin line follows the load with this time constant
inline constexpr double kStripFirstSeconds = 0.7;      // JAGE's logo moves for the first time this long after it came
inline constexpr double kStripAgainSeconds = 6.0;      // from one movement's start to the next one's
inline constexpr double kStripStepSeconds = 0.07;      // how long the strip stands in each place
// Where the strip through the letters stands in each step, to the right of its place in the drawing's units.
inline constexpr std::array<double, 14> kStripPlaces = {104, 104, -120, 230, 104, 104, 104, -190, 60, 260, 104, 104, 104, -70};

// Opacity of an entry that fades away before the next one.
[[nodiscard]] double logo_alpha(double tau, double d) noexcept;
// Scene weight at fraction u of the handoff.
[[nodiscard]] double final_fade_weight(double u) noexcept;
// Fractional travel per logo and per sequence, independent of their duration.
[[nodiscard]] double logo_zoom_rate(const SplashSettings& s) noexcept;
[[nodiscard]] double background_zoom_rate(const SplashSettings& s) noexcept;
[[nodiscard]] double logo_scale(double tau, double d, double rate) noexcept;
[[nodiscard]] double background_scale(double t, double total, double rate) noexcept;
// Where the strip stands `seconds` after the logo came, as `kStripPlaces`; 0: the logo stands still. No movement begins at or after
// `fade_start` (below 0: no fade yet), one under way goes on.
[[nodiscard]] double strip_place(double seconds, double fade_start = -1) noexcept;

struct Box { double width = 0, height = 0, centre_x = 0, centre_y = 0; };
struct Rect { double x0 = 0, y0 = 0, x1 = 0, y1 = 0; [[nodiscard]] double width() const noexcept { return x1 - x0; } [[nodiscard]] double height() const noexcept { return y1 - y0; } };
// The box a logo is fitted into on a W x H screen (pixels, origin top-left); `below`: the engine logo is drawn under it.
[[nodiscard]] Box logo_box(double screen_w, double screen_h, bool below) noexcept;
// The engine logo slot: under the logos or alone in the centre; height defaults to one quarter of the short side.
[[nodiscard]] Box engine_slot(double screen_w, double screen_h, bool centred, double height = kEngineSlotHeight) noexcept;
// An image of image_w x image_h fitted into `box` keeping its aspect (pixel size irrelevant), scaled by `scale` about the box centre.
[[nodiscard]] Rect fit_rect(const Box& box, double image_w, double image_h, double scale = 1.0) noexcept;
// Cover scale of a background image: max(W / iw, H / ih).
[[nodiscard]] double cover_scale(double screen_w, double screen_h, double image_w, double image_h) noexcept;
// The same Gaussian width in source texels along both axes.
void blur_sigma(double image_w, double image_h, double& sigma_x, double& sigma_y) noexcept;
[[nodiscard]] int blur_radius(double sigma) noexcept;
// Correction strength shared by the CPU and the composite pass.
[[nodiscard]] double overlay_strength(double opacity) noexcept;
// The overlay on a display-encoded colour (channels 0..1), in place.
void apply_overlay(SplashStyle style, double opacity, double rgb[3]) noexcept;
[[nodiscard]] std::array<std::uint8_t, 3> apply_overlay8(SplashStyle style, double opacity, std::array<std::uint8_t, 3> rgb) noexcept;

// Where the loading screen's parts sit on a W x H screen (pixels, origin top-left), m = min(W, H): the bar min(0.6 W, 0.25 (W + H))
// wide and 0.008 m high around 0.88 H, the indicator a ring of radius 0.03 m at 0.07 m above it, the status line 0.03 m high at 0.045 m below.
struct LoadingLayout {
    Rect bar;
    double indicator_x = 0, indicator_y = 0, indicator_radius = 0, indicator_half_width = 0;
    double text_centre_x = 0, text_centre_y = 0, text_height = 0, text_max_width = 0;
    double start_text_height = 0;    // the first start's calm status line: 0.02 m high
};
[[nodiscard]] LoadingLayout loading_layout(double screen_w, double screen_h) noexcept;
// The start line's shown progress after `dt` seconds toward `target`: an exponential ease that never goes back; below 0: not known.
[[nodiscard]] double ease_progress(double shown, double target, double dt) noexcept;
// The background colour after the style's overlay (display-encoded sRGB, 0..1), as the first frame and platform launch screens show it.
[[nodiscard]] std::array<double, 3> background_rgb(const SplashSettings& s) noexcept;
// The colour of indicator, bar and status line: the setting's, or the style's when its alpha is 0.
[[nodiscard]] std::array<double, 3> progress_rgb(const SplashSettings& s) noexcept;

// ---- timeline -------------------------------------------------------------------------------
enum class EntryKind : std::uint8_t { Image, Pause, Engine };
struct TimelineEntry {
    EntryKind kind = EntryKind::Pause;
    double start = 0, duration = 0;
    std::int32_t logo = -1;          // index into SplashSettings::logos (and SplashImages::logos); -1 for a generated entry
};
struct Timeline {
    bool shown = true;               // show_splash
    bool engine_below = false;       // the engine logo runs under the whole sequence
    std::vector<TimelineEntry> entries;
    double total = 0;                // D: the sum of the entry durations
    double cut = -1;                 // the second end_logos ended them at; below 0: they run out at D
};
// Entry list: durations clamp to 2..10, engine entries only in AllSequential, missing images become pauses.
// A sequence shorter than minimum_seconds ends at that minimum, its last entry held (a pause when there is none).
[[nodiscard]] Timeline build_timeline(const SplashSettings& s, const std::vector<bool>* image_present = nullptr);
// The logos end at `t`, before D: what shows then stands until the final fade takes it. Once, and not after D.
void end_logos(Timeline& tl, double t) noexcept;
[[nodiscard]] double logos_end(const Timeline& tl) noexcept;  // D, or where they were ended

// ---- one frame ------------------------------------------------------------------------------
enum class Phase : std::uint8_t { Logos, Holding, Fading, Done };
struct LogoDraw {
    bool visible = false;
    EntryKind kind = EntryKind::Image;
    std::int32_t logo = -1;          // the settings' logo index (Image entries)
    Rect rect;                       // screen pixels, origin top-left
    double alpha = 0;
};
// The loading screen over the frame (manual 16, "Loading screen"): `evaluate` gives alpha and time, the host the rest.
struct LoadingDraw {
    double alpha = 0;                // 0: nothing of it draws; fades in over 0.3 s once the logos ran out
    double time = 0;                 // seconds the indicator turns by
    double progress = -1;            // the bar, 0 to 1; below 0: not known, no bar
    bool start = false;              // the first start (evaluate): status line and thin line under the held logo, no bar, ring or image
    std::uint32_t text_width = 0, text_height = 0;  // the status line's image in pixels; 0: none
};
struct FrameParams {
    std::uint32_t width = 0, height = 0;
    double time = 0;                 // seconds since the first splash frame
    Phase phase = Phase::Logos;
    bool portrait = false;           // H > W: the portrait background image when the settings have one
    double background_time = 0;      // the clock of the background zoom (frozen at D while holding)
    double background_scale = 1;     // zoom on top of the cover scale
    LogoDraw logo;                   // the current list entry
    LogoDraw engine;                 // the engine logo (Below, or its own entry)
    double engine_strip = 0;         // where the strip through its letters stands (`strip_place`); 0: the logo as it is
    double fade_start = -1;          // when the final fade began, -1 before
    double scene_weight = 0;         // 0 splash only, 1 scene only
    LoadingDraw loading;
};
// Pixel sizes of the images the frame needs: per settings logo (0 x 0: missing, drawn as a pause), the engine logo.
struct ImageSizes {
    std::vector<std::array<std::uint32_t, 2>> logos;
    std::array<std::uint32_t, 2> engine{1, 1};
};
// The frame at `t`; `scene_ready` < 0: not loaded yet. The final fade starts at max(D, scene_ready) for 0.5 s.
[[nodiscard]] FrameParams evaluate(const Timeline& timeline, const SplashSettings& s, const ImageSizes& sizes, double t, double scene_ready, std::uint32_t width, std::uint32_t height);

// A scene load's loading screen in play, `seconds` into it while it covers the frame: the background, loading image,
// ring, bar and status line, no logos (what the player's stage draws; the previews' --in-play).
[[nodiscard]] FrameParams play_loading_frame(const Timeline& timeline, const SplashSettings& s, double seconds, std::uint32_t width, std::uint32_t height);
// What the loading pass draws for a frame, shared by the presenter and the reference compositor.
struct LoadingParts {
    bool image = false, bar = false, indicator = false, text = false;
    [[nodiscard]] bool any() const noexcept { return visible > 0 && (image || bar || indicator || text); }
    double visible = 0;              // loading alpha times what the final fade leaves of the splash
    LoadingLayout layout;
    Rect text_rect;                  // the status line's image, centred and scaled down to the layout's width
    double bar_alpha = 1, text_alpha = 1;  // opacity of bar and status line: the start's thin line and calm line are lighter
    double head_cos = 1, head_sin = 0;  // where the indicator's bright head stands
    double progress = 0;
    std::array<double, 3> rgb{1, 1, 1};
};
[[nodiscard]] LoadingParts loading_parts(const SplashSettings& s, const FrameParams& f, bool has_image, bool has_status) noexcept;

// ---- settings in project.json ---------------------------------------------------------------
[[nodiscard]] core::json::Value settings_to_json(const SplashSettings& s);
// Reads the object through the schema (ranges, enum names); unknown keys are issues, never ignored silently.
[[nodiscard]] bool settings_from_json(const core::json::Value& v, SplashSettings& out, std::vector<std::string>& issues);
// The `splash` object of a project for a profile: the base object, then the profile's keys over it.
[[nodiscard]] core::json::Value project_splash_json(const core::json::Value& project_settings, const core::json::Value* profile_settings);
// Sets one field by dotted path ("logos.1.duration"); a style change moves an untouched default background colour.
[[nodiscard]] bool set_field(core::json::Value& splash, std::string_view path, const core::json::Value& value, std::string& error);
// One-line summary of the timeline (CLI, editor status).
[[nodiscard]] core::json::Value timeline_to_json(const Timeline& t);
[[nodiscard]] core::json::Value frame_to_json(const FrameParams& f);

// The strip of JAGE's logo as its own picture (jage/platform/app_icon.hpp, `SplashLogoImage::strip`); empty: the logo never moves.
struct LogoStrip {
    assets::Image image;
    std::uint32_t row = 0;                     // the logo's pixel row its first row lies on
};
// How the strip's picture lies on the logo, shared by the presenter and the reference compositor, all as shares of a height or width:
// a point of the logo at height v reads the rest at v * scale + offset and the strip half a picture below, `shift` further left.
struct StripMap { double scale = 0, offset = 0, edge = 0, shift = 0; };
[[nodiscard]] StripMap strip_map(std::uint32_t logo_height, std::uint32_t strip_height, std::uint32_t row, double place) noexcept;

// The decoded images of a splash: RGBA8, sRGB, straight alpha. HDR and 16-bit sources are clamped to 8 bits.
struct SplashImages {
    std::vector<assets::Image> logos;          // parallel to SplashSettings::logos; empty image: missing or a pause
    assets::Image engine;                      // JAGE's logo for the style (jage/platform/app_icon.hpp, splash_logo_images)
    LogoStrip strip;                           // the engine logo's; empty with `animation` Static
    assets::Image background, background_portrait;
    assets::Image loading;                     // the game's loading screen
    assets::Image status;                      // the status line as `render_status_line` drew it; the host swaps it when the text changes
    [[nodiscard]] ImageSizes sizes() const;
    [[nodiscard]] std::vector<bool> present() const;
};
// A missing image is an issue and draws as a pause; `screen_min_dimension` is min(W, H) in framebuffer pixels; `loading`: the loading image too.
[[nodiscard]] SplashImages load_images(const SplashSettings& s, std::string_view project_folder, std::uint32_t screen_min_dimension, std::vector<std::string>& issues, bool loading = true);
// The loading image alone, which no frame before the loading screen draws; false and an issue when it does not read.
[[nodiscard]] bool load_loading_image(const SplashSettings& s, std::string_view project_folder, assets::Image& out, std::vector<std::string>& issues);
// engine_logo_height as the decimal it was set to, clamped to 0.05..0.4.
[[nodiscard]] double engine_logo_fraction(const SplashSettings& s) noexcept;
// The engine logo's slot height in pixels on a target whose smaller side is `screen_min_dimension` pixels.
[[nodiscard]] std::uint32_t engine_logo_pixels(const SplashSettings& s, std::uint32_t screen_min_dimension) noexcept;
// The engine slot's width in pixels on that target, rounded up.
[[nodiscard]] std::uint32_t engine_slot_pixels(std::uint32_t screen_min_dimension) noexcept;
// JAGE's logo (the wordmark for dark surfaces, `light`: the logo for light ones) at the smallest embedded height a slot of
// `slot_width` by `slot_height` pixels draws at its size or smaller; a slot of no size yet: the largest. `strip`: its strip too.
[[nodiscard]] bool engine_logo_image(bool light, std::uint32_t slot_width, std::uint32_t slot_height, assets::Image& out, std::string& error, LogoStrip* strip = nullptr);
// The engine logo of the settings' style for a target whose smaller side is `screen_min_dimension` pixels; `strip` stays empty with Static.
[[nodiscard]] bool engine_logo_for(const SplashSettings& s, std::uint32_t screen_min_dimension, assets::Image& out, std::string& error, LogoStrip* strip = nullptr);

// A status line drawn with a font on the CPU: white with the glyphs' coverage in alpha, `pixel_height` high (ascender to descender),
// shaped with the font's GSUB and GPOS and cut at `max_width`. One thread at a time: the glyphs drawn are kept for the next line.
class StatusLine {
public:
    StatusLine();
    ~StatusLine();
    StatusLine(const StatusLine&) = delete;
    StatusLine& operator=(const StatusLine&) = delete;
    // `font_file`: a TTF or OTF; empty: the engine's faces, Roboto first, the others opened at a run of their script. False when it does not read.
    [[nodiscard]] bool open(std::string_view font_file, std::string& error);
    [[nodiscard]] bool render(std::string_view utf8, std::uint32_t pixel_height, std::uint32_t max_width, assets::Image& out) const;
    [[nodiscard]] std::size_t faces_open() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The text of the start's status line: the game's own when it sets one, else the engine's step words when the project shows them, else none.
[[nodiscard]] std::string loading_status(const SplashSettings& s, std::string_view game, std::string_view engine);
// The font file of a project's status line: the setting's under the project folder; empty: the engine's default font.
[[nodiscard]] std::string status_font_file(const SplashSettings& s, std::string_view project_folder);
// One status line of a project's settings for a W x H screen into `images.status`; false with the reason when the font does not read.
// `start`: the first start's calm line under the logo; else the loading screen's line under the bar.
[[nodiscard]] bool draw_status(const SplashSettings& s, std::string_view project_folder, std::string_view text, std::uint32_t width, std::uint32_t height, SplashImages& images, std::string& error, bool start = false);

// The built-in test configuration: two generated logos and a pause, a checker background with blur.
void test_configuration(SplashSettings& s, SplashImages& images);

// Draws `frame` on the CPU with the presenter's rules; the GPU output matches it within 2 per channel.
class ReferenceCompositor {
public:
    ReferenceCompositor(const SplashSettings& settings, const SplashImages& images);
    // `scene`: RGBA8 display-encoded pixels of the first scene (width x height), or nullptr for black.
    void render(const FrameParams& frame, std::vector<std::uint8_t>& rgba, const std::vector<std::uint8_t>* scene = nullptr);
    [[nodiscard]] const assets::Image& blurred(bool portrait) JAGE_LIFETIMEBOUND;  // the blurred background (tests)
private:
    const SplashSettings& settings_;
    const SplashImages& images_;
    std::vector<assets::Image> logos_;  // the images premultiplied, as the presenter uploads them
    assets::Image engine_, strip_, background_[2], loading_;
    assets::Image blurred_[2];
    bool blurred_ready_[2] = {false, false};
};
// The image with its colour times its alpha, rounded to 8 bits: what both paths sample, so an edge never blends in the colour of transparent texels.
[[nodiscard]] assets::Image premultiplied(const assets::Image& straight);
// The separable Gaussian both paths use: radius from blur_radius, normalised weights, clamped edges, 8-bit rounding between passes.
[[nodiscard]] assets::Image blur_image(const assets::Image& src, double sigma_x, double sigma_y);

}  // namespace jage::splash

JAGE_SCHEMA_TRAITS_NAMED(jage::splash::SplashLogo, "SplashLogo");
JAGE_SCHEMA_TRAITS_NAMED(jage::splash::SplashSettings, "SplashSettings");
