// A transparent fragment that passed the depth test can share its pixel with a nearer opaque edge.
float depth_behind(float2 pixel, float surface, float scene) {  // source: own, manual 15 "Particles"
    if (gCamera.sun_visibility.w <= 1u || surface - scene <= 0.0001 * surface) return scene;
#if JAGE_BINDLESS_SLOTS
    int2 here = int2(pixel), last = int2(gCamera.viewport.xy) - 1;
    float farthest = scene;
    [loop] for (int k = 0; k < 4; ++k) {
        int2 step = k < 2 ? int2(1 - 2 * k, 0) : int2(0, 5 - 2 * k);
        int2 at = clamp(here + step, int2(0, 0), last);
        farthest = max(farthest, bindless_load(gPush.depth, int3(at, 0)).r);
    }
#else
    // Opposite corners give left and top, then bottom and right.
    float2 here = floor(pixel);
    float2 a = bindless_gather_red(gPush.depth, gPush.scene_sampler, here / gCamera.viewport.xy).xz;
    float2 b = bindless_gather_red(gPush.depth, gPush.scene_sampler, (here + 1.0) / gCamera.viewport.xy).xz;
    float farthest = max(max(a.x, a.y), max(b.x, b.y));
#endif
    return farthest < surface ? gCamera.viewport.w : farthest;
}
