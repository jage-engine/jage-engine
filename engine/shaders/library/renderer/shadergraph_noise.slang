// source: jarzynski2020, xxhash-spec, own, manual 21 "Noise hashes"
module shadergraph_noise;

static const uint kGridX = 0x9E3779B1u, kGridY = 0x27D4EB2Fu, kGridBias = 0x165667B1u;
static const uint kGridFirst = 0x85EBCA77u, kGridSecond = 0xC2B2AE3Du;

uint2 grid_cell(float2 p) { return uint2(int2(clamp(p, -2147483648.0, 2147483520.0))); }
uint3 grid_cell(float3 p) { return uint3(int3(clamp(p, -2147483648.0, 2147483520.0))); }

uint2 grid_axes(uint2 cell) {
    return cell * uint2(kGridX, kGridY) + uint2(0u, kGridBias);
}

uint4 grid_fold(uint4 words, bool fast) {
    return fast ? words : words ^ (words >> 15u);
}

uint grid_first(bool fast) { return fast ? kGridY : kGridFirst; }

uint3 grid_products(uint key, bool fast) {
    uint word = grid_fold(uint4(key, 0u, 0u, 0u), fast).x;
    return word * uint3(grid_first(fast), kGridSecond, kGridX);
}

uint3 grid_hash(uint2 cell, bool fast) {
    uint2 axes = grid_axes(cell);
    return grid_products(axes.x ^ axes.y, fast);
}

uint3 grid_hash(uint3 cell) {
    uint2 axes = grid_axes(cell.xy);
    uint word = (axes.x ^ axes.y) + cell.z * kGridSecond;
    return grid_products(word, false);
}

float4 grid_unit(uint4 words) { return float4(words >> 8u) * (1.0 / 16777216.0); }

public void sg_hash_fold_2_1_uint(uint2 cell, out uint value) { value = grid_hash(cell, false).x; }
public void sg_hash_fold_2_2_uint(uint2 cell, out uint2 value) { value = grid_hash(cell, false).xy; }
public void sg_hash_fold_2_3_uint(uint2 cell, out uint3 value) { value = grid_hash(cell, false); }
public void sg_hash_fold_3_1_uint(uint3 cell, out uint value) { value = grid_hash(cell).x; }
public void sg_hash_fold_3_3_uint(uint3 cell, out uint3 value) { value = grid_hash(cell); }

public void sg_hash_fold_2_1_float(float2 p, out float value) { value = grid_unit(grid_hash(grid_cell(p), false).xyzz).x; }
public void sg_hash_fold_2_2_float(float2 p, out float2 value) { value = grid_unit(grid_hash(grid_cell(p), false).xyzz).xy; }
public void sg_hash_fold_2_3_float(float2 p, out float3 value) { value = grid_unit(grid_hash(grid_cell(p), false).xyzz).xyz; }
public void sg_hash_fold_3_1_float(float3 p, out float value) { value = grid_unit(grid_hash(grid_cell(p)).xyzz).x; }
public void sg_hash_fold_3_3_float(float3 p, out float3 value) { value = grid_unit(grid_hash(grid_cell(p)).xyzz).xyz; }
public void sg_hash_fast_2_1_float(float2 p, out float value) { value = grid_unit(grid_hash(grid_cell(p), true).xyzz).x; }
public void sg_hash_fast_2_2_float(float2 p, out float2 value) { value = grid_unit(grid_hash(grid_cell(p), true).xyzz).xy; }

// Four corners in row order, with the axis products shared.
public float4 sg_noise_corners(float2 cell, bool fast) {
    uint4 axes = grid_axes(grid_cell(cell)).xyxy + uint4(0u, 0u, kGridX, kGridY);
    return grid_unit(grid_fold(axes.xzxz ^ axes.yyww, fast) * grid_first(fast));
}

// The three feature points of a Voronoi row.
public void sg_noise_row(float2 cell, int row, bool fast, out float3 first, out float3 second) {
    uint2 axes = grid_axes(grid_cell(cell));
    uint3 x = uint3(axes.x - kGridX, axes.x, axes.x + kGridX);
    uint y = axes.y + uint(row) * kGridY;
    uint4 words = grid_fold(x.xyzz ^ y, fast);
    first = grid_unit(words * grid_first(fast)).xyz;
    second = grid_unit(words * kGridSecond).xyz;
}
