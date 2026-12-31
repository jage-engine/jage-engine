// source: own, manual 21 "Global properties and keywords"
// Global shader graph properties: the renderer's float4 slot table, its own module as one more binding (manual 21).
module shadergraph_globals;
__exported import shadergraph;

#if JAGE_RECORD_TEXTURES
[vk::binding(kRecordGraphGlobals, 2)] public StructuredBuffer<float4> gGraphGlobals;
#define sg_global_at(i) asfloat(record_load4(kRecordGraphGlobals, (i) * 16u))
#else
public StructuredBuffer<float4> gGraphGlobals;
#define sg_global_at(i) gGraphGlobals[i]
#endif
public float4 sg_global(uint slot) { return sg_global_at(slot); }
// A Global Vector4 array property (manual 21): `a[i]` reads element i, clamped to the length.
public struct SGGlobalArray {
    public uint first;
    public uint length;
    public __subscript(uint i) -> float4 { get { return sg_global_at(first + min(i, length - 1u)); } }
}
public SGGlobalArray sg_global_array(uint first, uint length) { SGGlobalArray a; a.first = first; a.length = length; return a; }
// The last frame's values lie behind this frame's, as many slots on as slot 0 says as a number (0: no value changed).
public bool sg_globals_changed() { return sg_global_at(0u).x != 0.0; }
public float4 sg_last_global(uint slot) { return sg_global_at(slot + uint(sg_global_at(0u).x)); }
public SGGlobalArray sg_last_global_array(uint first, uint length) { return sg_global_array(first + uint(sg_global_at(0u).x), length); }
