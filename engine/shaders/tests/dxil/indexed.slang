// A fragment stage whose second loop goes on with `continue`: DXC cannot unroll it, so v and w stay in indexable storage.
struct Push { float4 cells[8]; uint mask; };
[[vk::push_constant]] ConstantBuffer<Push> gPush;

[shader("fragment")]
float4 fsMain(float4 position : SV_Position) : SV_Target {
    float4 v[8];
    float w[8];
    [unroll] for (int k = 0; k < 8; ++k) {
        v[k] = gPush.cells[k] * position.x;
        w[k] = v[k].x > 0.5 ? v[k].y : 0.0;
    }
    float4 acc = float4(0.0, 0.0, 0.0, 0.0);
    [unroll] for (int k = 0; k < 8; ++k) {
        if (w[k] <= 0.0) continue;
        if (((gPush.mask >> uint(k)) & 1u) == 0u) continue;
        acc += v[k] * w[k];
    }
    return acc;
}
