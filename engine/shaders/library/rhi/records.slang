// source: own, manual 07 "Records"

// The records a draw reads from a storage buffer, as texel fetches in the slots profile: two RGBA32UI record textures 2048
// texels wide hold the buffers, and JageRecordMap gives each storage slot its texture and first texel (manual 07, "Records").
module records;

public static const uint kRecordSlots = 12;
public static const uint kRecordTextureWidth = 2048;

#if JAGE_RECORD_TEXTURES
public struct RecordMapData { public uint4 slots[kRecordSlots]; };
[vk::binding(1, 1)] public ConstantBuffer<RecordMapData> JageRecordMap;
[vk::binding(6, 1)] public Sampler2D<uint4> gRecords[2];

// The texel of linear index `t` in a record texture.
int3 record_texel(uint t) { return int3(int(t & (kRecordTextureWidth - 1u)), int(t / kRecordTextureWidth), 0); }

// The 16 bytes at a byte offset of the buffer bound at storage slot `slot`; the offset rounds down to 16.
public uint4 record_load4(uint slot, uint byte_offset) {
    const uint4 m = JageRecordMap.slots[slot];
    const int3 at = record_texel(m.y + (byte_offset >> 4u));
#if JAGE_SLOT_INDEXED
    return gRecords[min(m.x, 1u)].Load(at);
#else
    if (m.x == 0u) return gRecords[0].Load(at);
    return gRecords[1].Load(at);
#endif
}
public uint record_load(uint slot, uint byte_offset) { return record_load4(slot, byte_offset)[(byte_offset >> 2u) & 3u]; }
public uint2 record_load2(uint slot, uint byte_offset) {
    const uint4 v = record_load4(slot, byte_offset);
    return (byte_offset & 8u) != 0u ? v.zw : v.xy;
}
#endif

// N records of 16 bytes, the raw form of a record struct whose std430 layout has no padding of its own.
public struct RecordWords<let N : int> { public uint4 words[N]; }

#if JAGE_RECORD_TEXTURES
// Record `index` of a structured buffer of T, N uint4 words a record, at storage slot `slot`: one map read, one choice of the record texture.
public T record_at<T, let N : int>(uint slot, uint index) {
    const uint4 m = JageRecordMap.slots[slot];
    const uint t0 = m.y + index * uint(N);
    RecordWords<N> r;
#if JAGE_SLOT_INDEXED
    const uint u = min(m.x, 1u);
    [ForceUnroll] for (int k = 0; k < N; ++k) r.words[k] = gRecords[u].Load(record_texel(t0 + uint(k)));
#else
    if (m.x == 0u) { [ForceUnroll] for (int k = 0; k < N; ++k) r.words[k] = gRecords[0].Load(record_texel(t0 + uint(k))); }
    else { [ForceUnroll] for (int k = 0; k < N; ++k) r.words[k] = gRecords[1].Load(record_texel(t0 + uint(k))); }
#endif
    return reinterpret<T>(r);
}
#endif
