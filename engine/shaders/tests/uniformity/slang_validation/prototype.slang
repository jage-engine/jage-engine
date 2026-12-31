// Slang 2026.19 -validate-uniformity prototype: every index below is uniform per draw; see README.md.
import bl;
struct Push { uint tex; uint smp; uint a; uint b; };
ConstantBuffer<Push> gPush;
struct Mat { uint tex; uint smp; float2 pad; };
StructuredBuffer<Mat> gMats;
struct VSOut { float4 position : SV_Position; float2 uv : TEXCOORD0; nointerpolation uint idx : TEXCOORD1; };
float4 helper(uint t, float2 uv) { return sample_bindless(t, gPush.smp, uv); }
float4 helperUv(float2 uv, uint t) { return sample_bindless(t, gPush.smp, uv); }
[shader("fragment")]
float4 fsA(VSOut i) : SV_Target { Mat m = gMats[gPush.tex]; return sample_bindless(m.tex, m.smp, i.uv); }
[shader("fragment")]
float4 fsB(VSOut i) : SV_Target { return sample_bindless(gPush.tex, gPush.smp, i.uv); }
[shader("fragment")]
float4 fsC(VSOut i) : SV_Target { return helper(gPush.a, i.uv); }
[shader("fragment")]
float4 fsD(VSOut i) : SV_Target { return helperUv(i.uv, gPush.a); }
[shader("fragment")]
float4 fsE(VSOut i) : SV_Target { return bindless_texture(gPush.tex).Sample(bindless_sampler(gPush.smp), i.uv); }
[shader("fragment")]
float4 fsF(VSOut i) : SV_Target { return sample_bindless(gPush.tex, gPush.smp, i.uv) + sample_bindless(gPush.a, gPush.smp, i.uv); }
