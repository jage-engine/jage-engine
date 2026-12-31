// source: own, manual 46 "Sliced and Tiled"
// Sliced and Tiled sprites' grid (manual 46): sprite.slang draws by it, the editor's id pass picks by it.
module sprite_grid;

// One axis of the grid: its line (0 to 3) at the drawn position (0, the low border's share, 1 less the high one's, 1) and the texel
// position from the rect's low edge, the centre spanning `tiles` of its own width.
public float2 sprite_grid_line(uint line, float share_lo, float share_hi, float border_lo, float border_hi, float size, float tiles) {
    float centre = max(size - border_lo - border_hi, 0.0) * tiles;
    if (line == 0u) return float2(0.0, 0.0);
    if (line == 1u) return float2(share_lo, border_lo);
    if (line == 2u) return float2(1.0 - share_hi, border_lo + centre);
    return float2(1.0, border_lo + centre + border_hi);
}

// Tiled: an unwrapped texel position past the low border folds into the centre, inset by half a texel so no tile edge filters in a
// border's texels; past the centre's repeats it continues in the high border.
public float sprite_fold(float c, float border_lo, float border_hi, float size, float tiles) {
    float centre = size - border_lo - border_hi;
    if (centre < 1.0 || c <= border_lo) return c;
    float t = c - border_lo, span = centre * tiles;
    if (t >= span) return c - span + centre;
    return border_lo + clamp(t - floor(t / centre) * centre, 0.5, centre - 0.5);
}
