// source: own, manual 07 "Derivatives"
// Fine derivatives: HLSL ddx, ddy and fwidth are coarse on D3D12 but per-pixel on Metal and Vulkan.
module derivatives;

public float3 fine_ddx(float3 v) {
    __target_switch {
    case hlsl: return ddx_fine(v);
    default: return ddx(v);
    }
}
public float3 fine_ddy(float3 v) {
    __target_switch {
    case hlsl: return ddy_fine(v);
    default: return ddy(v);
    }
}
public float fine_width(float v) {
    __target_switch {
    case hlsl: return abs(ddx_fine(v)) + abs(ddy_fine(v));
    default: return fwidth(v);
    }
}
public float2 fine_ddx(float2 v) {
    __target_switch {
    case hlsl: return ddx_fine(v);
    default: return ddx(v);
    }
}
public float2 fine_ddy(float2 v) {
    __target_switch {
    case hlsl: return ddy_fine(v);
    default: return ddy(v);
    }
}
