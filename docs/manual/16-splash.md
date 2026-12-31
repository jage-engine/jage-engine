# 16 - Splash screen and the first frame

## Game guide - Preview the splash screen

The splash screen covers the time between launching a game and seeing its first scene. Preview it when you add a logo or want to check how a slow load looks.

### Set the first image

Edit `settings.splash` in `project.json`. Merge these keys into the existing object to keep your other settings.

```json
{
  "show_splash": true,
  "animation": "Static",
  "background_color": [0.1, 0.1, 0.1, 1],
  "minimum_seconds": 2
}
```

| Setting | Purpose |
|---|---|
| `style` | Choose a light or dark logo treatment |
| `background_portrait` | Provide a separate image for tall screens |
| `minimum_seconds` | Keep the splash visible for at least this long |

Leave out `background_color` to use the background of the engine logo. Choose `LightOnDark` for a near-black background or `DarkOnLight` for a pale one. If you have already chosen the colours of an image, set `overlay_opacity` to 0 to keep them. A higher value helps the logo stand out.

With `Dolly`, each logo grows gently into its frame. A longer sequence slows the background movement and keeps the same final crop. Choose `Static` to hold everything still, the JAGE logo too.

The JAGE logo moves by itself: 0.7 seconds after it appears its letters jump sideways for about a second, and again every six seconds while a longer load goes on. In `jage play` a game that is ready quickly ends the logo before it moves; add `--full-splash` to see the whole start.

### Show a picture while a level loads

`loading_image` is the picture of a load during the game, not of the start. The start shows `background_image`. Set both to the same file if you want one picture everywhere.

```json
{
  "background_image": "splash/title.png",
  "loading_image": "splash/loading.png"
}
```

The picture appears, with a bar and a line of text over it, while a scene loads that asked for the loading screen: `Scenes.LoadAsync(world, "level-2", SceneMode.Single, loadingScreen: true)`. Look at it without starting the game:

```sh
jage splash render . --in-play --size 1280x720 --out previews
```

### Check a slow start

1. Render several points in time with the scene ready after three seconds.
2. Inspect the first image, the logo and the handover to the scene.
3. Repeat with the width and height reversed to check cropping.

```sh
jage splash render . --size 1280x720 --times 0,1,2,3 --scene-ready 3 --out previews
```

The player draws the same picture. `jage play . --offscreen --splash --frames 5 --screenshot start.png` saves what a player sees first, from the real start of your game.

A short minimum does not make the game load faster. The first scene still needs to be ready before it can take over.

## Engine reference

`engine/splash` (`jage::splash`) presents the splash from the first frame while the engine and first scene load. The last logo stays in place until the scene is ready. One fade takes the player straight into the game.

## The setting

`SplashSettings` describes `settings.splash` in `project.json` for the inspector, generated docs and C# surface. `project_splash_json` merges overrides in `profiles[].settings.splash` by key.

| Field | Values |
|---|---|
| `show_splash` | On by default. When off, only the background colour with its overlay shows until the final fade. |
| `style` | `LightOnDark` (default) or `DarkOnLight`. |
| `animation` | `Static` (nothing moves), `Dolly` (default) or `Custom`. JAGE's logo moves in both of these. |
| `logo_zoom`, `background_zoom` | Fractions of the available travel from 0 to 1 in `Custom`. |
| `show_engine_logo` | Show the engine logo, on by default. It moves ("The logo moves") unless `animation` is `Static`. |
| `engine_logo_height` | Slot height as a fraction of the shorter screen side, from 0.05 to 0.4. The default is 0.25. A wide drawing can reach the slot width first. |
| `draw_mode` | `EngineLogoBelow` (default) or `AllSequential`. |
| `logos[]` | Each entry has an `image` relative to the project and a `duration` of 2 to 10 seconds. An empty path gives a pause. Set `engine_logo` to give the engine its own entry in `AllSequential`. |
| `overlay_opacity` | From 0 for the original colours to 1 for full correction (default). |
| `background_color` | Display-encoded sRGB and alpha in [0, 1]. The style defaults are #05070A and #F2F5F7, both opaque. |
| `background_image`, `background_portrait` | Any image format from chapter 10. The player converts the image to 8 bits per channel and scales it to cover the screen. |
| `blur_background` | Blur the background image, on by default. |
| `minimum_seconds` | From 0 (use the sequence length) to 30. A longer minimum holds the last entry, or a pause for an empty list. On the wall clock `jage play` can end the sequence as soon as the game is ready, even before this minimum, unless `--full-splash` is set (chapter 26, "Startup"). |
| `start_status` | Show a status line under the logo when loading outlasts the sequence. On by default. |
| `start_line` | Show a thin progress line under the logo, above the status line. On by default. |
| `show_progress` | Show the activity indicator and progress bar during a load in play. On by default. |
| `progress_color` | Four values in [0, 1] for the lines, indicator and bar. Alpha zero selects the style default. |
| `loading_image` | Scale this image to cover the screen during a load in play. The splash background shows through transparent areas or when the image is absent. Use `background_image` to show the same artwork at launch. |
| `loading_text` | Show the game's `Application.LoadingStatus` under the bar in play. On by default. |
| `show_engine_status` | Show the current engine step without counts until the game supplies its own text. On by default. The step names remain in `loading.engine_steps`, the log and `--json` either way. Turn off both `start_status` and `start_line` for the logo alone. |
| `loading_font` | TTF or OTF relative to the project. An empty path selects the engine faces, Roboto for Latin, Greek and Cyrillic and Noto Sans SC, KR and Thai for their scripts (chapter 13). |
| `loading_audio` | Game audio waits for the fade by default. Enable this to play it under the splash and loading screen (chapter 26). |

Images that cannot be read draw as pauses and are reported (`load_images`). Switching `style` through `set_field` (the editor) moves an untouched default background colour to the other style's default.

## Timing and layout

### From the first logo to the game

The clock in `timeline.cpp` uses seconds. `build_timeline` lays out each entry immediately after its predecessor so that two marks never cover one another. The project format allows 2 to 10 seconds per entry and a minimum sequence length of 0 to 30 seconds. The two-second default is the shortest permitted entry. At that length we give a mark one full second at full strength and divide the rest equally between its entrance and exit. Each ramp therefore takes half a second, even for longer entries. A longer duration buys reading time. The last entry and the engine logo below the list have an entrance only. The final fade takes both away.

To start and stop at rest, accelerate at a constant rate for the first half of a ramp and decelerate for the second half. On a unit interval the area under that triangle of speed must be one, so its peak is two and its rising slope is four. Integrating gives `R(u) = 2 u²` up to halfway and `1 - 2 (1 - u)²` afterwards. Clamp the argument to [0, 1]. For elapsed time `t` in an entry of duration `d`, use `R(min(t, d - t) / 0.5)`, or `R(t / 0.5)` for the last entry. The logo below uses the time since launch.

Let `D` be the larger of the sum of durations and the requested minimum. The picture stops at `D`, or at the earlier time set by `end_logos`. Freeze both zooms and both opacities at that instant so the handoff never restarts a motion. Only the engine logo's strip keeps its own clock ("The logo moves"). The fade starts when both the sequence and the first scene are ready. The player's fixed-clock startup contract gives it 30 frames at 60 Hz. Using exactly that span (0.5 seconds) keeps the wait as short as the contract allows. The scene weight is `R(seconds into the fade / 0.5)` on the display values. Neither a separate exit ramp nor the progress line delays the game.

With `AllSequential` the engine's entry uses its own duration and the centred slot. If enabled and absent it comes first. With `EngineLogoBelow` and no other entries it occupies the centre alone. Both automatic entries take the shortest duration. With `show_splash` off the sequence has length zero.

### Placing the two marks

Use the same square around screen centre in landscape and portrait. Its side is `m = min(W, H)`. Divide it into 16 cells so the default engine height of `0.25 m` spans four cells and we can reserve space in quarter heights. In the formulas below a cell is `g = m / 16`.

- Leave an eighth of each dimension clear on either side of a single game logo. Its centred box is `min(3 W / 4, 24 g)` by `min(3 H / 4, 24 g)`. The short side is 12 cells. Capping the long side at twice that keeps even a wide banner within the middle of a panoramic display.
- With a second mark below, use the same width and the upper eight cells of the square. Inset one cell at each end of that half. This gives a height of `6 g` centred at `H / 2 - 4 g`.
- Centre the engine slot horizontally. Inset its sides one more cell than the single logo on a square to keep the credit secondary, giving `10 g` of width. Its height is `engine_logo_height m`. Alone it sits at screen centre. Below a game logo it sits at `H / 2 + 3 g`, one cell above the lower half's centre to make room for the start lines. Even at the maximum height its top lies `3 - 0.4 * 8 = -0.2` cells from the centre, leaving 0.8 cells below the game box. Its bottom leaves at least 1.8 cells on screen.
- Fit a drawing of size `iw` by `ih` about the box centre. The largest common scale that satisfies both bounds is `min(box width / iw, box height / ih)`. The background needs to reach both edges, giving the opposite bound `max(W / iw, H / ih)`. Crop it about screen centre. If `H > W` use the portrait image when present.

### Zoom

Measure the motion as a share of the fitted size over the whole entry or background sequence. This bounds the crop regardless of the number of logos. In `Custom` each edge can travel up to one sixteenth of the corresponding dimension, one grid cell on a square. Both edges move, giving a scale change of `zoom / 8`. `Dolly` uses half that range for the game logo and one quarter for the background to keep the foreground moving faster. `Static` sets both changes to zero.

With fractional travel `a` for the game logo and `b` for the background, the multipliers are `1 - a R(1 - t / d)` on the entry clock and `1 + b R(t / D)` on the sequence clock. The logo ends exactly at its fit and the background always covers the screen. A zero duration gives unit scale. The engine drawing keeps its size and place. What moves in it is the strip through its letters ("The logo moves").

### Colour

The two fills restore the plates stripped from JAGE's own drawings. The `background` rectangles of `jage-wordmark-flat-dark.svg` and `jage-logo-flat-light.svg` in `engine/platform/icon/brand` give #05070A and #F2F5F7. The start and progress lines use white on dark and the dark plate colour on light to stand out across the same range. An explicit colour overrides the fill.

Use the background end of the display range as the reference. Choose black (`p = 0`) for light marks and white (`p = 1`) for dark ones. At full correction every channel must be at least as close to that end as to the other. The furthest distance `d = max |c - p|` must then satisfy `d <= 1 - d`. The two sides balance at `1/2`. Leave colours that already satisfy this constraint alone.

For larger distances, reduce the excess above balance. We want fine control near full correction, so the remaining excess goes to zero with zero slope there. The lowest degree polynomial with that property and value one at zero opacity is `(1 - opacity)²`. Half opacity leaves a quarter of the excess. Move every channel the same fraction towards the chosen end to preserve the ratios of the distances. That fraction is `[1 - (1 - opacity)²] (d - 1/2) / d`. This is continuous at balance and cannot overshoot either end.

## The engine logo

The logo files are in `engine/platform/icon/brand/` (chapter 04, `app_icon.hpp`), copied unchanged from the brand set (`brand/README.md` names its folders). `jage app-icon` renders the wordmark for dark surfaces and the logo for light surfaces without their plates (`assets::without_background` drops the `<rect id="background">`) at 64, 128, 256 and 512 pixels high into `png/splash-dark-<h>.png`, `png/splash-light-<h>.png` and the embedded table (`platform::splash_logo_images(light)`), each with its strip `png/splash-<dark|light>-<h>-strip.png` ("The logo moves"). `engine_logo_for` takes the style's drawing at the smallest height the slot draws at its size or smaller (`engine_logo_image`: 675 by 270 pixels at 1080p takes the 256 one), and a target of no size yet the largest. `app_icon_current.py` holds the PNGs equal to a fresh render.

### The logo moves

The strip through the lower half of the letters, between 417 and 253 units above their baseline, jumps sideways in hard steps. Its blue and pink edges, the braces and the tagline stand still. The logo begins and ends as the whole drawing. The website's logo moves in the same way.

- `strip_place(seconds, fade_start)` gives the strip's place from the time alone. A movement begins `kStripFirstSeconds` (0.7 s) after the logo came and again every `kStripAgainSeconds` (6 s) for as long as the load holds the logo. It takes the 14 places of `kStripPlaces` in turn, `kStripStepSeconds` (0.07 s) in each: 104, 104, -120, 230, 104, 104, 104, -190, 60, 260, 104, 104, 104 and -70 units to the right of the strip's own place, in the drawing's units (`platform::kSplashLogoUnits`, 5835.62 across the picture). Then it stands in its own place, which is the answer 0. The first movement ends at 1.68 s, inside the shortest time a logo stands, so no start is longer for it.
- The clock starts with the logo: with the start alone or below a game's logos, with its entry in `AllSequential`. It runs on while the logo is held. A movement under way when the final fade starts goes on under it. None begins from then on. `evaluate` writes the place into `FrameParams::engine_strip`, 0 with `Static`.
- `jage app-icon` bakes the strip beside every logo picture. `assets::split_letters` parts the letters, the element `wordmark` of the drawing, from everything else. `png/splash-<dark|light>-<h>-strip.png` holds the rows of the strip and one more at each end, first without the letters, below them the letters alone, at the logo's width. The strip begins and ends on whole rows and the first part keeps the letters in the strip's first and last row, so the colours of the edges shine through no seam. At 256 pixels high the strip's file is 883 by 54 pixels. `platform::SplashLogoImage` names its `strip` and the logo's row it starts on (`strip_row`).
- At rest a frame draws the whole logo's picture and reads nothing of the strip, so it is the drawing pixel for pixel. In a step the composite takes the strip's rows from the strip's picture (`strip_map`): the rest, and over it the strip `place / kSplashLogoUnits` of the logo's width further right, sampled bilinearly. It is the same pass and pipeline. Half a texel inside both ends the rows are the logo's own, so the change between the pictures shows nowhere. With `Static` the strip is neither decoded nor uploaded.
- At the default height on a 1920 by 1080 screen a step changes the brightness of at most 0.21 percent of the screen's pixels.
- The launch pictures of phones are a colour without a logo, and the credits page and the logo kit show the whole drawing.

## The start

A slow start keeps the same picture so the player can tell that the first load is still in progress. The status and progress lines appear beneath the held logo (section "Timing and layout"). `evaluate` marks every frame `loading.start`; `loading.alpha` comes in over `kLoadingFadeSeconds` (0.3 s) once the timeline ran out, so a start that never waits past its logos shows nothing more than the logo.

- The parts (`loading_parts` with `loading.start`, `m = min(W, H)`): `kStartGap` (0.04 m) under the lowest logo (the engine logo, else the last logo, else the screen's middle) a thin line `kStartLineWidth` (0.16 m) wide and `kStartLineHeight` (0.0022 m, 1 pixel at least) high, its filled part at `kStartLineAlpha` (0.75) and its track at a quarter of that, the progress eased (`ease_progress`, time constant `kStartLineEaseSeconds` 0.8 s, never back; the line is always a little behind the load, and the fade starts when the scene is ready, not when the line is full); half a gap under it the calm status line, `start_text_height` (0.02 m, 9 pixels at least) high at `kStartTextAlpha` (0.6). Both in `progress_rgb`. No ring, no bar, no loading image. `start_line` and `start_status` switch them off; with both off the start is the logo alone.
- The line's text (`loading_status`): the game's `Application.LoadingStatus`, else the engine's step words without counts while `show_engine_status` is on (chapter 26, "Loading screen"); a long first-start shader build reads "Preparing shaders".

## Loading screen in play

A scene load that asks for the loading screen (chapter 26) covers the frames with the splash background, `loading_image` and the engine's ring, bar and status line. The frame parameters are the stage's own with `loading.start` false.

- The parts (`loading_layout`, `m = min(W, H)`): a bar `min(0.6 W, 0.25 (W + H))` wide and `0.008 m` high (2 pixels at least) with round ends around `0.88 H`, its track at a quarter of the colour and its filled part at full; an activity indicator, a ring of radius `0.03 m` at `0.07 m` above the bar whose bright head turns once in `kIndicatorTurnSeconds` (1.2 s); the status line, `0.03 m` high (10 pixels at least) at `0.045 m` below the bar, scaled down to `0.9 W` when it is wider. Indicator, bar and line share `progress_rgb`. `show_progress` switches indicator and bar off, `loading_text` the line (the game's status); with both off and no `loading_image` there is no pass.
- The player reads `loading_image` on the loader thread for the presenter on the game's device (`SplashStage::prepare_fade`), the only one that draws a loading screen in play: the start reads no byte of it (the voxel game's 3.3 MB `loading.png`).
- The game's loading screen is `loading_image`: an image and the engine's bar and status line over it, not a UI document. The UI system draws through the renderer's device and canvas pipelines, takes its fonts and documents through the script services and is driven by the game's frames, and all of that exists only once the loader thread is through; the loading screen has to move before, on the splash's own device with nothing of the game loaded. From its first frame on a game draws what it likes behind `Application.HoldSplash` (chapter 26).
- `StatusLine` (`engine/splash/src/status_line.cpp`) draws one line on the CPU: the text shaped with the font's GSUB and GPOS per script run, each run with the face of its script (a setting's own font for every run; the engine's faces open at the first run of their script, so a Latin line reads Roboto's 515 KB and no 8.3 MB CJK face; `StatusLine::faces_open`, test `splash.loading`), right-to-left text through the RTL pipeline (chapter 12) in visual order, each glyph's signed distance field (`assets::render_sdf`, radius 2 pixels, cached per size) turned into coverage at whole pixels. The result is a white RGBA8 image with the coverage in alpha. `draw_status` does it once for the tools; the player has a thread for it (chapter 26).
- Drawing: `splash_loading.slang`, one full-screen pass after the composite with premultiplied blending (`Presenter::record` adds it when `loading.alpha` is above 0; `prepare_loading` builds its two stages, its pipeline and the composite's pipeline of the same format beforehand, so the player's start makes the composite before its pipeline list's replay, which cannot read the composite's shipped stages). The start's thin line is the pass's bar at the line's rectangle; `LoadingParts::bar_alpha` and `text_alpha` reach the shader in the push constants' last two words. `loading_parts` decides what a frame draws for the pass and for `ReferenceCompositor`, which blends the same coverage formulas on the CPU; `splash.loading` holds the GPU frame within 2 per channel of it, for the start's parts and for a loading screen in play.

## Drawing

The composite and blur passes each use a single triangle. Vertices at (0, 0), (2, 0) and (0, 2) cover the unit square without an internal seam. Move them to clip space with `2 p - 1` and flip the vertical axis for the top-left origin. The composite samples the premultiplied background over its fill before the colour correction. The presenter sends `1 - (1 - opacity)²` once per frame. The shader uses `d = max(rgb)` for black and `d = 1 - min(rgb)` for white in the correction derived under "Colour". Both marks then blend over that result with their own opacity, so the correction never tints them. The engine logo's strip is laid over the rest of the logo before that blend, so a fading logo fades as one picture.

The blur should soften detail across about half a grid cell on the source's short side while leaving the larger shapes visible. Allocate that span to the four central standard deviations of a Gaussian. The same width on both axes keeps circles round, so `sigma = min(iw, ih) / (16 * 2 * 4)` texels before the cover scale. For a profile whose logarithm falls as squared distance, write `w(k) = exp(-a k²)`. Unit weight at the centre fixes the multiplier and curvature `w''(0) = -1 / sigma²` fixes `a = 1 / (2 sigma²)`. The radial weight factors because `x² + y²` is a sum. This gives one horizontal and one vertical pass. The presenter computes the coefficient once per pass.

Use `ceil(3 sigma)` neighbours on either side. At three standard deviations the weight has fallen to `exp(-4.5)`, about one percent of the centre. Budget at most 255 reads per axis on a large image, keeping both passes together below 512 reads per texel. With one centre and two equal wings this permits 127 neighbours on either side. Cap sigma at `127 / 3` so the cutoff still covers the full three standard deviations. Clamp samples at the edges and divide by the sum of weights to keep a uniform fill unchanged. For 1024 by 512 this gives sigma 4 and 25 reads on each axis, once per background.

The presenter selects its shader target from `Capabilities::shader_code`, through the shared target table (chapter 07), including external devices, and so does the census: `census_stages(device)` asks the compiler for the six stages in `rhi::shader_target(device)`, the target the device's presenter draws with, so a census on an OpenGL ES device records `glsl-es` (or `glsl-es-indexed` on `gl32`) stages. No call picks a target from a backend's name: the table has no row whose graphics name is `gles`, and the lookup by name answered `spirv` for that device, stages its presenter never asks for. `precompile_stages(target, directory)` takes the target itself, which `jage splash precompile` reads from the platform descriptor's `kShaderTarget` (`metal` on macOS, `dxil` on Windows). Test `splash.gpu` `the_census_asks_for_the_stages_the_device_draws_the_splash_with` pins it on the machine's native device and on its OpenGL ES device (the class `JAGE_RHI_DEVICE_CLASS` names): the request log of a census names six stages, all of the device's target, and the presenter of that device draws its first frame within 2 per channel of the reference.

- `Presenter` (`jage/splash/presenter.hpp`) draws a frame through the render graph on every RHI backend (Metal, D3D12): two blur passes per background image run once into a persistent texture (`engine/shaders/library/splash/splash_blur.slang`; `init` makes the blur's stages and pipeline only when a background image is there and `blur_background` is on, so a splash of a colour and logos compiles no pipeline it never draws with on a first start after an install, when the splash's pipeline cache is empty: test `splash.gpu` `a_splash_without_a_background_image_makes_no_blur_pipeline`), then one full-screen composite pass per frame, and the loading pass over it while the loading screen shows (section "Loading screen"), (`splash_composite.slang`): background, overlay, the current logo and the engine logo with their fades, the 8-bit quantisation, the blend with the scene texture (a linear scene, the renderer's HDR target, is encoded to sRGB first; no scene fades to black). `render_to_image` reads one frame back (rows at the RHI's `texture_copy_pitch`, which D3D12 requires for any width that is not a multiple of 64 pixels, chapter 08). Every splash texture (logos, engine logo, backgrounds, the blurred copies) is created with `BindlessResidency::Global`, in the bindless range every constant-buffer window mirrors (chapter 08), so the composite reads them in any window, the low profile included.
- `ReferenceCompositor` draws the same frame on the CPU with the presenter's rules (pixel centres, bilinear sampling with clamped edges, the same separable kernel, radius `ceil(3 sigma)` capped at 127). The tests require the GPU frame within 2 per channel of it on Metal and D3D12 and two GPU renders of a frame to be byte-identical; the editor preview uses it.
- Profiler zones `splash.init`, `splash.record`, `splash.frame`, `splash.load`.

## First frame

The boot sequence (`Boot`, `jage/splash/boot.hpp`) is the same on every platform:

1. The platform layer creates the window (or display layer) with `WindowDesc::background` set to the splash background colour after the overlay. The operating system fills the window with it before anything is presented (macOS: the NSWindow and CAMetalLayer background colour; Windows: the `WM_ERASEBKGND` brush). `jage splash play` creates it hidden and shows it after the first present.
2. The RHI creates the device and the swapchain.
3. The splash images load for the framebuffer in pixels, never the window size in points (`load_images(settings, folder, min(framebuffer W, H))`: on a Retina window the engine logo comes from the embedded size that covers `engine_logo_height` of the pixel height; a framebuffer without a size yet takes the largest embedded size, which every later size draws scaled down, `splash.layout`). `Boot::start_swapchain` initialises only the splash presenter (two shaders through the shader cache, the splash images) and presents the first splash frame.
4. Then the loader thread (from `platform::start_thread_with_stack`, with `BootDesc::loader_stack_bytes` of stack, the job workers' 8 MiB by default; a thread the system refuses fails `start_*` with "the loader thread could not start", which `splash.boot` checks with a stack no address space has) runs `BootDesc::load(error, cancel)` (engine subsystems, the first scene's documents and world), while every `Boot::frame` presents the splash on the logo timeline. When the load finished, `BootDesc::prepare` creates the scene's GPU objects on the main thread; that moment is "first scene ready". `load` or `prepare` returning false is a failed load with its `error` in `BootReport::error` ("load returned false" when it set none); in a build with exceptions an exception thrown by a game's `load` or `prepare` is one too, with its message (chapter 02 "Errors"; `splash.boot` checks both, the exception half where there are exceptions); a `Boot` destroyed before the load finished sets `cancel`, which every wait inside `load` observes, and then joins the loader.
5. From the final fade on, `BootDesc::render_scene` draws the scene into a transient texture of the frame graph, and the composite blends it in. `Boot::finished` turns true when the fade is complete; further frames show the scene.

`BootReport` records the stage times (first present, load start and end, prepared, fade start, done, frame count); `jage splash play` prints it.

### The player's start

The player (chapter 26, "Startup") shows the splash with `SplashStage` (`engine/player/src/splash_stage.cpp`): the setting, the timeline and the `Presenter` of this chapter, and not `Boot`, because the game loads on a device of its own.

- Two devices, none used by two threads at once: the splash's (`jage-splash`, its pipeline cache in `<user cache>/JAGE/pipelines/splash`, so its first frame loads no archive of the game's) with the window's swapchain on the main thread while the load runs and on the thread `jage-splash` while the game's first frames run hidden (`present_on_thread`; a resize stops that thread, resizes and starts it again; chapter 26, "The splash's thread"), and the game's on the loader thread until the load is through, then on the main thread and its render thread.
- The window is created with `WindowDesc::background` set to the background colour after the overlay (`splash::background_rgb`), so the system's fill and the first frame have one colour. Mobile builds put the same colour on the system's launch screen before the process presents (Android 12 and newer: `windowSplashScreenBackground` with a transparent `windowSplashScreenAnimatedIcon`; iOS device and simulator: `UILaunchScreen` `UIColorName` `JageSplashBackground` in `Assets.car`, chapter 28, "iOS").
- The six shader stages come compiled out of the player's layout. `jage splash precompile --out <dir>` writes `splash_blur.vsMain`, `splash_blur.fsBlur`, `splash_composite.vsMain`, `splash_composite.fsComposite`, `splash_loading.vsMain` and `splash_loading.fsLoading` for the platform's shader target (`.metal.bin` or `.dxil.bin`: the derivation key, the reflected bindings, the code, as `shaders::stage_entry` writes and `shaders::read_stage_entry` reads it; fuzz harness `shaders_stage_entry`), and `jage_player_layout` runs it into `shaders/splash/precompiled/` of every laid-out player and of the runtime `jage build` copies, where the signed manifest lists the files and the checked mount reads them. A macOS client's build rewrites the six `.metal.bin` stages with the Metal libraries the toolchain compiled of their text (chapter 28, "Metal libraries"), so the splash of a built game compiles nothing either. `Presenter::init` takes a stage from there before it asks the shader cache or a compiler, so the first frame waits for neither, also in a player that ships no compiler and whose build's shader census never saw the splash. Without a compiled library, Metal creates it from the stage source when the stage is created. Building a `.metallib` in advance requires the optional Metal toolchain.
- An engine that starts a project from its sources (`jage play`) finds the six stages in the set it brings compiled (chapter 07, "The shaders an engine brings"; the table is `splash::stage_requests`), so the first picture with an empty store waits for no compiler. Where no store holds a stage (an engine built with `--target jage` alone or with `JAGE_START_SHADERS=OFF`, a sanitizer build, a splash shader somebody changed), no frame waits for it either: `Presenter::init_beside` compiles it on the lazy pipelines' worker, `record` draws the background colour until it is there, and the timeline begins with the first picture that draws the logos (`SplashStage::advance`), so none of their time is lost. `logos_drawn` and `first_logo_ms` of the startup report name that picture. A stage that does not compile is one message, the background colour stays and the game starts. A run on a fixed clock, one that takes a picture, a recording and an input script compile them before the first frame (`init`). `splash.loading` `a_splash_that_nothing_holds_compiled_shows_its_colour_until_it_is` pins it. The blur's two are asked for only with a background image to blur. `splash.loading` `the_engines_own_set_answers_every_stage_of_the_splash` starts a presenter with an empty store: every stage comes from the set, none is compiled.
- The loader thread starts right after the first splash frame (`Host::begin_loading`), so the load runs behind the logo from its first frame; the loading pass of the splash's device is built after that beside the frames, on the lazy pipelines' worker (`prepare_loading_beside`, chapter 08), so no picture of the start stands for its two shaders: the start's lines come with the first frame after it is made, and the loader waits for no pipeline. A run on a fixed clock and one that takes a picture build it on the main thread (`prepare_loading`), so each of their frames holds the lines.
- While the game loads, each `Host::frame` polls events and calls `SplashStage::frame` at most once to present the timeline with no scene, paced by the swapchain or the native caller: the logos, held, with the thin line and the status line the host feeds it each frame (`feed`; the loader's steps, chapter 26, "Loading screen"). The status line is drawn by the thread `jage-status` (the font is megabytes to read), and a frame takes the image when it is there.
- The hidden frames and the handover: with the load through the stage presents on its own thread, the held logos as during the load, while the game's frames run hidden on the main thread (chapter 26, "Startup"); the frame that finds the game ready (its first frame after one that built no shader and no pipeline, or `Application.ReleaseSplash` of a game that holds the splash) and the logos run out stops that thread, the stage releases its presenter, swapchain and device, and the game's device opens the window's swapchain. A second `Presenter`, made on the game's device by the loader thread as the last step of the load, then records the composite over the game's frame each frame (`record_fade`; the frame with its screen panels is display-encoded in a `BGRA8Unorm` texture of the frame graph), and the fade starts with that frame. Before the handover the loader thread draws the booted world into a texture nobody sees (the warm-up, chapter 26), `warm_fade` adding this composite and the loading pass, so the pipelines of the fade's frames stand. With the fade done the logos' textures are released (`finish_start`) and the frames are the game's alone; the stage stays for a scene load that asks for the loading screen (`play_wanted`: the background and the loading screen over the frame in 0.3 s, the 0.5 s fade out when the load ended).
- The clock is the wall clock; in a fixed-rate run with `--splash` one frame is 1 / rate seconds; the clock waits for the load and then shows one frame for each hidden game frame and each frame of the wait for the logos (`tick`), so the logos run out 2 s of simulated frames after the load on any machine, whatever the load cost (chapter 26, "Startup").
- Not run in a window on the development Mac, where no agent run may open one: the windowed path is `player.startup` in the `macos-gui` job. Direct3D 12 allows one swapchain per window, so the handover destroys the splash's swapchain and device before the game's device makes its own; read from the code, not run on Windows.

### Platform contract (console backends)

A console backend implements the same three platform pieces and nothing else: the display layer with the splash background as its initial fill, a native surface for the RHI swapchain, and the frame pacing of `Boot::frame` on the platform's vsync. It must present the first `Boot` frame before it starts anything else of the engine (file system mounts beyond the splash images, audio, network, the asset database), and keep presenting while the loader runs, so the system's launch screen is followed directly by the splash with no black frame. The splash images ship inside the build next to the boot data; the engine logo comes from the embedded PNG set.

## Tools

- `jage splash preview <project|test> [--profile <name>] [--size WxH] [--times t,...] [--scene-ready s] [--progress p] [--status <text>] [--in-play] [--out <dir>]`: the timeline and per-time frame parameters as JSON; with `--out` the frames from the reference compositor as `splash-<time>.png`. A time between the logos' end and `--scene-ready` shows the start's lines under the held logo: the thin line at `--progress` (without it at the share of that wait that is over), the status line `--status`. `--in-play` shows a scene load's loading screen instead (`play_loading_frame`: background, `loading_image`, ring, bar at `--progress`, status line at the in-play height, `--times` counted from its start), so a project tunes it without a game run.
- `jage splash render <project|test> --out <dir> [--profile <name>] [--times t,...] [--size WxH] [--scene-ready s] [--progress p] [--status <text>] [--in-play] [--compare]`: the frames through the GPU presenter; `--compare` checks them against the reference (exit 1 above 2 per channel). `test` is the built-in test configuration (`test_configuration`: Dolly, the engine logo below, a 512 x 256 magenta and a 256 x 256 green logo of 2 s each, then a 2 s pause, a 1024 x 512 checker background with blur, overlay 0.5).
- `jage splash precompile --out <dir>`: the splash's six shader stages for the platform's shader target, as a player's layout ships them ("The player's start").
- `jage splash play <project> [--scene <name>] [--profile <name>] [--size WxH] [--headless --out <dir> --times t,...] [--load-delay s] [--hold s]`: the boot on a project with the Forward+ renderer behind the splash; headless runs on a simulated 60 Hz clock with the load finishing at `--load-delay`.
- Editor commands `splash.get`, `splash.set` (dotted field path, `profile` for an override), `splash.preview` (frame JSON, optional PNG; `progress` and `status` for the start's lines, `in_play` for a scene load's loading screen): CLI twins through `jage edit splash.*`, MCP tools of the same names. The Project Settings panel shows the schema-driven Splash Image inspector; the Game tab (`Cmd+9`) shows the splash preview as its second source (its bar's dropdown "Game | Splash", `game.configure source=splash`, chapter 14 "Game view"; Project Settings' "Preview in Game view" sets it) and plays it with a time slider in landscape, portrait and square. The loading screen's settings are fields of the same struct: `jage edit splash.set field=loading_image value=assets/loading.png`, `field=show_progress value=false`, `field=progress_color value=[1,0.8,0.2,1]`, and the MCP tool `splash.set` with the same arguments.
- Colour validation: `background_color` and `progress_color` must be 4 finite floats in 0..1 (`[r, g, b, a]`, display-encoded sRGB). A colour of the wrong length or with any channel outside 0..1 falls back to its schema default, fails `splash.set` without mutating the object, and emits a diagnostic naming the field and the 0..1 range whenever `project.json` loads in the player, editor, `jage splash` and `jage build` (pinned by `splash.settings` and `editor.commands` `project_open_reports_invalid_splash_colours`).
- Tests (`engine/splash/tests/test_splash.cpp`): `splash.timeline`, `splash.layout`, `splash.zoom`, `splash.overlay` and `splash.background` check the definitions in "Timing and layout", "The logo moves" and "Drawing"; `splash.settings` the JSON round trip, the profile overrides, the field edits and invalid colour rejection; `splash.reference` the reference compositor's pixels; `splash.gpu` the presenter against it, the two edges of a unit sigma blur and the overlay, the moving logo in both styles, landscape and portrait, whose frames at rest are byte for byte those of `Static`, and deterministic output; `splash.loading` the start's lines under the held logo and the loading screen in play (layout, when they show, the settings, the status line in the default font, the eased line, the GPU pass against the reference); `splash.boot` the first frame, a slow load (the engine logo is held, moves again after 6 s and rests as before, no second screen), the fade, cancel and a failed load; `splash.cli` `jage splash preview` and `render`.
- Test-scene probe `splash/splash`: the formulas on the test configuration, the GPU frames against the reference, determinism, a waiting frame with the start's lines against the reference, and a headless boot in which the first frame is presented before the loader starts and the fade ends on the scene.
