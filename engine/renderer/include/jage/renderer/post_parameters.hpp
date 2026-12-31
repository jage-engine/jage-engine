#pragma once
#include "jage/renderer/post.hpp"

namespace jage::renderer {

// f(effect, name, parameter) for every parameter of the stack, under the names of the volume profile file (manual chapter 15, "Post-processing").
template <typename F>
void visit_post_parameters(PostSettings& s, F&& f) {
    f("Tonemapping", "mode", s.tonemapping.mode);
    f("Tonemapping", "filmicShoulderStrength", s.tonemapping.shoulder_strength); f("Tonemapping", "filmicLinearStrength", s.tonemapping.linear_strength); f("Tonemapping", "filmicLinearAngle", s.tonemapping.linear_angle); f("Tonemapping", "filmicToeStrength", s.tonemapping.toe_strength);
    f("Tonemapping", "filmicToeNumerator", s.tonemapping.toe_numerator); f("Tonemapping", "filmicToeDenominator", s.tonemapping.toe_denominator); f("Tonemapping", "filmicWhitePoint", s.tonemapping.white_point); f("Tonemapping", "filmicExposureBias", s.tonemapping.exposure_bias);
    f("Bloom", "dirtTexture", s.bloom.dirt_texture); f("Bloom", "threshold", s.bloom.threshold); f("Bloom", "intensity", s.bloom.intensity); f("Bloom", "scatter", s.bloom.scatter); f("Bloom", "clamp", s.bloom.clamp); f("Bloom", "tint", s.bloom.tint); f("Bloom", "highQualityFiltering", s.bloom.high_quality_filtering); f("Bloom", "filter", s.bloom.filter); f("Bloom", "downscale", s.bloom.downscale); f("Bloom", "maxIterations", s.bloom.max_iterations); f("Bloom", "dirtIntensity", s.bloom.dirt_intensity);
    f("ColorAdjustments", "postExposure", s.color_adjustments.post_exposure); f("ColorAdjustments", "contrast", s.color_adjustments.contrast); f("ColorAdjustments", "colorFilter", s.color_adjustments.color_filter); f("ColorAdjustments", "hueShift", s.color_adjustments.hue_shift); f("ColorAdjustments", "saturation", s.color_adjustments.saturation);
    f("Vignette", "color", s.vignette.color); f("Vignette", "center", s.vignette.center); f("Vignette", "intensity", s.vignette.intensity); f("Vignette", "smoothness", s.vignette.smoothness); f("Vignette", "rounded", s.vignette.rounded);
    f("ChromaticAberration", "intensity", s.chromatic_aberration.intensity);
    f("FilmGrain", "type", s.film_grain.type); f("FilmGrain", "intensity", s.film_grain.intensity); f("FilmGrain", "response", s.film_grain.response); f("FilmGrain", "texture", s.film_grain.texture);
    f("LensDistortion", "intensity", s.lens_distortion.intensity); f("LensDistortion", "xMultiplier", s.lens_distortion.x_multiplier); f("LensDistortion", "yMultiplier", s.lens_distortion.y_multiplier); f("LensDistortion", "center", s.lens_distortion.center); f("LensDistortion", "scale", s.lens_distortion.scale);
    f("WhiteBalance", "temperature", s.white_balance.temperature); f("WhiteBalance", "tint", s.white_balance.tint);
    f("ShadowsMidtonesHighlights", "shadows", s.shadows_midtones_highlights.shadows); f("ShadowsMidtonesHighlights", "midtones", s.shadows_midtones_highlights.midtones); f("ShadowsMidtonesHighlights", "highlights", s.shadows_midtones_highlights.highlights); f("ShadowsMidtonesHighlights", "shadowsStart", s.shadows_midtones_highlights.shadows_start); f("ShadowsMidtonesHighlights", "shadowsEnd", s.shadows_midtones_highlights.shadows_end); f("ShadowsMidtonesHighlights", "highlightsStart", s.shadows_midtones_highlights.highlights_start); f("ShadowsMidtonesHighlights", "highlightsEnd", s.shadows_midtones_highlights.highlights_end);
    f("LiftGammaGain", "lift", s.lift_gamma_gain.lift); f("LiftGammaGain", "gamma", s.lift_gamma_gain.gamma); f("LiftGammaGain", "gain", s.lift_gamma_gain.gain);
    f("SplitToning", "shadows", s.split_toning.shadows); f("SplitToning", "highlights", s.split_toning.highlights); f("SplitToning", "balance", s.split_toning.balance);
    f("ChannelMixer", "redOutRedIn", s.channel_mixer.red_out_red); f("ChannelMixer", "redOutGreenIn", s.channel_mixer.red_out_green); f("ChannelMixer", "redOutBlueIn", s.channel_mixer.red_out_blue);
    f("ChannelMixer", "greenOutRedIn", s.channel_mixer.green_out_red); f("ChannelMixer", "greenOutGreenIn", s.channel_mixer.green_out_green); f("ChannelMixer", "greenOutBlueIn", s.channel_mixer.green_out_blue);
    f("ChannelMixer", "blueOutRedIn", s.channel_mixer.blue_out_red); f("ChannelMixer", "blueOutGreenIn", s.channel_mixer.blue_out_green); f("ChannelMixer", "blueOutBlueIn", s.channel_mixer.blue_out_blue);
    f("DepthOfField", "mode", s.depth_of_field.mode); f("DepthOfField", "gaussianStart", s.depth_of_field.gaussian_start); f("DepthOfField", "gaussianEnd", s.depth_of_field.gaussian_end); f("DepthOfField", "gaussianMaxRadius", s.depth_of_field.gaussian_max_radius); f("DepthOfField", "highQualitySampling", s.depth_of_field.high_quality_sampling);
    f("DepthOfField", "focusDistance", s.depth_of_field.focus_distance); f("DepthOfField", "aperture", s.depth_of_field.aperture); f("DepthOfField", "focalLength", s.depth_of_field.focal_length); f("DepthOfField", "bladeCount", s.depth_of_field.blade_count); f("DepthOfField", "bladeCurvature", s.depth_of_field.blade_curvature); f("DepthOfField", "bladeRotation", s.depth_of_field.blade_rotation);
    f("MotionBlur", "mode", s.motion_blur.mode); f("MotionBlur", "quality", s.motion_blur.quality); f("MotionBlur", "intensity", s.motion_blur.intensity); f("MotionBlur", "clamp", s.motion_blur.clamp);
    f("ColorLookup", "texture", s.color_lookup.texture); f("ColorLookup", "contribution", s.color_lookup.contribution);
    f("ScreenSpaceLensFlare", "intensity", s.lens_flare.intensity); f("ScreenSpaceLensFlare", "tintColor", s.lens_flare.tint); f("ScreenSpaceLensFlare", "bloomMip", s.lens_flare.bloom_mip);
    f("ScreenSpaceLensFlare", "firstFlareIntensity", s.lens_flare.first_intensity); f("ScreenSpaceLensFlare", "secondaryFlareIntensity", s.lens_flare.secondary_intensity); f("ScreenSpaceLensFlare", "warpedFlareIntensity", s.lens_flare.warped_intensity); f("ScreenSpaceLensFlare", "warpedFlareScale", s.lens_flare.warped_scale);
    f("ScreenSpaceLensFlare", "samples", s.lens_flare.samples); f("ScreenSpaceLensFlare", "sampleDimmer", s.lens_flare.sample_dimmer); f("ScreenSpaceLensFlare", "vignetteEffect", s.lens_flare.vignette); f("ScreenSpaceLensFlare", "startingPosition", s.lens_flare.starting_position); f("ScreenSpaceLensFlare", "scale", s.lens_flare.scale);
    f("ScreenSpaceLensFlare", "streaksIntensity", s.lens_flare.streaks_intensity); f("ScreenSpaceLensFlare", "streaksLength", s.lens_flare.streaks_length); f("ScreenSpaceLensFlare", "streaksOrientation", s.lens_flare.streaks_orientation); f("ScreenSpaceLensFlare", "streaksThreshold", s.lens_flare.streaks_threshold);
    f("ScreenSpaceLensFlare", "resolution", s.lens_flare.resolution); f("ScreenSpaceLensFlare", "chromaticAbberationIntensity", s.lens_flare.chromatic_aberration);
    f("PaniniProjection", "distance", s.panini_projection.distance); f("PaniniProjection", "cropToFit", s.panini_projection.crop_to_fit);
    f("Exposure", "compensation", s.exposure.compensation); f("Exposure", "minEv100", s.exposure.min_ev100); f("Exposure", "maxEv100", s.exposure.max_ev100);
    f("Exposure", "adaptBrighter", s.exposure.adapt_brighter); f("Exposure", "adaptDarker", s.exposure.adapt_darker); f("Exposure", "lowPercent", s.exposure.low_percent);
    f("Exposure", "highPercent", s.exposure.high_percent); f("Exposure", "skyWeight", s.exposure.sky_weight);
    f("AmbientOcclusion", "intensity", s.ambient_occlusion.intensity); f("AmbientOcclusion", "radius", s.ambient_occlusion.radius);
    f("Reflections", "strength", s.reflections.strength); f("Reflections", "roughness", s.reflections.roughness);
}
// f(name, curve) for the eight grading curves
template <typename F>
void visit_post_curves(PostSettings& s, F&& f) {
    f("master", s.color_curves.master); f("red", s.color_curves.red); f("green", s.color_curves.green); f("blue", s.color_curves.blue);
    f("hueVsHue", s.color_curves.hue_vs_hue); f("hueVsSat", s.color_curves.hue_vs_sat); f("satVsSat", s.color_curves.sat_vs_sat); f("lumVsSat", s.color_curves.lum_vs_sat);
}

}  // namespace jage::renderer
