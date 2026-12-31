// source: own, manual 15 "Debug views"
// The prepass's surfaces under a debug view whose programs are still made or were refused (manual 15).
import bindless;
#include "bindless_ops.slang"

struct PlainPush { uint normals; uint depth; uint view; float beyond; float4 clip; };  // beyond: depths nothing drew; clip: the projection's rows z and w over the view's z
ConstantBuffer<PlainPush> gPush;

struct PlainOut { float4 color : SV_Target0; float depth : SV_Depth; };
struct PlainDepthOut { float4 color : SV_Target0; float linear_depth : SV_Target1; float depth : SV_Depth; };

// Normals as the normals view shows them, any other view a grey surface in the shape light of the level views.
PlainOut plain_surface(float2 pixel, out float eye_depth) {
    int3 at = int3(int2(pixel), 0);
    eye_depth = bindless_load(gPush.depth, at).r;
    if (eye_depth >= gPush.beyond) discard;
    float3 n = bindless_load(gPush.normals, at).xyz;
    float shade = 0.65 + 0.35 * saturate(dot(n, normalize(float3(0.4, 0.85, 0.35))));
    PlainOut o;
    o.color = float4(gPush.view == 2u ? n * 0.5 + 0.5 : float3(0.4, 0.4, 0.4) * shade, 1.0);
    float z = -eye_depth * 1.001;  // behind the surface itself, which passes in front once its program is made
    o.depth = saturate((gPush.clip.x * z + gPush.clip.y) / (gPush.clip.z * z + gPush.clip.w));
    return o;
}

[shader("fragment")]
PlainOut fsPlain(float4 position : SV_Position) {
    float eye_depth;
    return plain_surface(position.xy, eye_depth);
}

// With the frame's linear depth target beside the colour.
[shader("fragment")]
PlainDepthOut fsPlainDepth(float4 position : SV_Position) {
    PlainDepthOut o;
    PlainOut p = plain_surface(position.xy, o.linear_depth);
    o.color = p.color;
    o.depth = p.depth;
    return o;
}
