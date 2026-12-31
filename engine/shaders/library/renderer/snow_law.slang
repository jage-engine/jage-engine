// source: own, manual 38 "The law of the lying snow"
// The law of the lying snow without its relief (manual 38, "Lying snow"): the camera's surfaces and the scene clipmap's cells read it.
module snow_law;

public static const float3 kSnowColour = float3(0.87, 0.89, 0.92);

// the share of the ground the snow covers at `height`, in the frame of `snow`'s own, on a face of steepness `up`
public float snow_share(float4 snow, float4 wind, float height, float up) {
    return snow.x * saturate(1.0 + (height - snow.y) * snow.z) * smoothstep(snow.w, wind.z, up);
}
// how much a face looks up: the mean of its two normals, less on the side the wind blows onto
public float snow_up(float3 vertex_normal, float3 normal, float2 towards) { return 0.5 * (vertex_normal.y + normal.y) + 0.12 * min(dot(vertex_normal.xz, towards), 0.0); }
