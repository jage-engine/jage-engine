// source: own, manual 15 "Debug views"
// The Scene view's modes without a material's vertex stage: a mesh's own positions, and its unrolled triangles for a device without line fill.
import common;
import lake_patch;
#include "instance_id.slang"
#include "view_mode_lines.slang"

struct ViewModePush { uint instance_base; uint water; float sea_level; uint pad0; };
ConstantBuffer<ViewModePush> gPush;

struct BaryOut {
    float4 position : SV_Position;
    float3 bary : TEXCOORD0;
};

// A mesh as it lies in its buffers; the ocean's rings lie flat around the camera.
[shader("vertex")]
float4 vsWireframeMesh(float3 position : POSITION, float2 uv1 : TEXCOORD1, uint instance_id : SV_JageInstance) : SV_Position {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    float4 world = mul(inst.world, float4(position, 1.0));
    if (gPush.water != 0u && uv1.x > 0.5) world.xyz = float3(position.x + gCamera.position.x, gPush.sea_level, position.z + gCamera.position.z);
    return mul(gCamera.view_projection, world);
}

// A mesh's triangles unrolled with their barycentric coordinates.
[shader("vertex")]
BaryOut vsWireframeBary(float3 position : POSITION, float3 bary : TEXCOORD0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    BaryOut o;
    float3 world = mul(inst.world, float4(position, 1.0)).xyz;
    // a lake's patch lies where the water's own shader places it, without the wake's height
    if ((inst.flags & kInstanceWaterPatch) != 0u) world = lake_patch_point(lake_patch_of(inst.world, inst.world_inverse_transpose), position.xz).world;
    o.position = mul(gCamera.view_projection, float4(world, 1.0));
    o.bary = bary;
    return o;
}

[shader("fragment")]
float4 fsWireframeBary(BaryOut i) : SV_Target {
    float edge = triangle_lines(i.bary, kWireLeast);
    if (edge <= 0.01) discard;
    return float4(0.78, 0.84, 0.92, edge);
}

[shader("fragment")]
float4 fsWireframeBaryOverlay(BaryOut i) : SV_Target {
    float edge = triangle_lines(i.bary, kOverlayLeast);
    if (edge <= 0.01) discard;
    return float4(0.02, 0.025, 0.035, 0.72 * edge);
}
