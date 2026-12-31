// source: own, manual 07 "Binding checks"
// A fragment stage of its own module whose parameter texture shares register 0 with the vertex stage's: half of each stage's texel.
Texture2D<float4> gFragmentInput;

struct SplitOut { float4 position : SV_Position; float4 value : COLOR0; };

[shader("fragment")]
float4 fsSplit(SplitOut i) : SV_Target {
    return i.value * 0.5 + gFragmentInput.Load(int3(1, 0, 0)) * 0.5;
}
