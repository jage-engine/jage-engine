// The samples of a pixel that a share of alpha to coverage takes (manual 15).
module sample_share;

// `taken` samples of 2, 4 or 8, every third one from `first`: that row as bits, turned round. No loop, so nothing a graph hands in can make it long
public uint samples_from(uint first, uint taken, uint samples) {  // source: own, manual 15 "Alpha to coverage"
    uint all = (1u << samples) - 1u;
    uint row = samples > 4u ? ((taken < 4u ? 0x49090100u : 0xDFDB5B4Bu) >> ((taken & 3u) * 8u)) & 0xFFu : (0xD910u >> (min(taken, 3u) * 4u)) & 0xFu;
    row = taken >= samples ? all : row;
    return ((row << first) | (row >> (samples - first))) & all;
}

// The samples a share of a pixel takes: each place of a surface its own, so leaves in a row hide what lies behind them as they do one by one
public uint share_samples(float share, uint samples, float3 place) {  // source: own, manual 15 "Alpha to coverage"
    float3 cell = floor(place * 9.0);
    uint first = uint(frac(52.9829189 * frac(dot(cell, float3(0.06711056, 0.00583715, 0.03791371)))) * float(samples)), taken = uint(saturate(share) * float(samples) + 0.5);
    return samples_from(min(first, samples - 1u), min(taken, samples), samples);
}
