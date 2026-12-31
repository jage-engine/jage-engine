// source: own, manual 15 "Depth pyramid"
// The depth pyramid's layout and reads (manual 15): per level a min and a max plane of 8x8 tiles, level 0 one plane.
module depth_pyramid;

// per level: offset of the min plane, of the max plane, width | height << 16, tiles per row; count.x the levels
public struct DepthPyramidInfo {
    public uint4 level[16];
    public uint4 count;
};

public uint pyramid_levels(DepthPyramidInfo info) { return info.count.x; }
public uint2 pyramid_size(DepthPyramidInfo info, uint level) { uint s = info.level[level].z; return uint2(s & 0xFFFFu, s >> 16u); }
public uint pyramid_texel(DepthPyramidInfo info, uint level, uint2 p) {
    uint tiles_x = info.level[level].w;
    return ((p.y >> 3u) * tiles_x + (p.x >> 3u)) * 64u + (p.y & 7u) * 8u + (p.x & 7u);
}
public uint pyramid_min_index(DepthPyramidInfo info, uint level, uint2 p) { return info.level[level].x + pyramid_texel(info, level, p); }
public uint pyramid_max_index(DepthPyramidInfo info, uint level, uint2 p) { return info.level[level].y + pyramid_texel(info, level, p); }
// the level-L texel over a level-0 pixel, clamped into the level
public uint2 pyramid_cell(DepthPyramidInfo info, uint level, int2 pixel) {
    uint2 size = pyramid_size(info, level);
    int2 c = pixel >> int(level);
    return uint2(clamp(c, int2(0, 0), int2(size) - 1));
}
