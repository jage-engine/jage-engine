// Record reads of the forward stages by index: the buffer expression in the table profiles, so their code stays as it was,
// and a record-texture read of common.slang in the slots profile (manual 07, "Records").
#if JAGE_RECORD_TEXTURES
#define material_at(i) material_record(i)
#define cluster_light_at(i) cluster_light_word(i)
#define probe_at(i) probe_record(i)
#define cluster_probe_at(i) cluster_probe_word(i)
#else
#define material_at(i) gMaterials[i]
#define cluster_light_at(i) gClusterLights[i]
#define probe_at(i) gProbes[i]
#define cluster_probe_at(i) gClusterProbes[i]
#endif
// A probe record whose fields a function reads: the record in the slots profile, its index in the table profiles, which read each field in place.
#if JAGE_RECORD_TEXTURES
#define ProbeRef ProbeData
#define probe_ref(i) probe_record(i)
#define probe_of(p) p
#else
#define ProbeRef uint
#define probe_ref(i) (i)
#define probe_of(p) gProbes[p]
#endif
// The prepass's receiver plane target, the last one: plain, or behind the rendering layers; only a frame that resolves the sun's shadow asks for it (manual 15).
#if !defined(JAGE_PREPASS_PLANE) || JAGE_PROFILE_LOW
#define PREPASS_PLANE_TARGET
#define PUBLIC_PREPASS_PLANE_TARGET
#define prepass_plane_out(o, n)
#define prepass_sky_out(o, n, v)
#else
#ifdef JAGE_PREPASS_LAYERS
#define PREPASS_PLANE_TARGET float4 plane : SV_Target3;
#define PUBLIC_PREPASS_PLANE_TARGET public float4 plane : SV_Target3;
#else
#define PREPASS_PLANE_TARGET float4 plane : SV_Target2;
#define PUBLIC_PREPASS_PLANE_TARGET public float4 plane : SV_Target2;
#endif
#define prepass_plane_out(o, n) o.plane = plane_target(n)
#define prepass_sky_out(o, n, v) o.plane = plane_target(n, all(abs(o.normal.xyz - (v)) < 0.0001))
#endif
// word i of an indirect draw's buffer b, passed down as a parameter in the table profiles
#if JAGE_RECORD_TEXTURES
#define draw_word(b, i) record_load(kRecordDrawBuffer, (i) * 4u)
#else
#define draw_word(b, i) b[i]
#endif
