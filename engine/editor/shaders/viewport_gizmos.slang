// source: own, manual 14 "Scene gizmos and camera preview"
import bindless;

struct Primitive { float4 a; float4 b; float4 c; uint4 meta; };
struct Instance { float4 x; float4 y; float4 z; uint4 flags; };
StructuredBuffer<Primitive> gPrimitives;
StructuredBuffer<Instance> gPoses;

struct Parameters {
    float4 right;     // pixels per metre at unit depth
    float4 up;        // orthographic half height, zero in perspective
    float4 forward;   // pixels per point
    float2 size;
    float2 scale;
    uint depth;
    uint ground;
    uint has;        // three flags below the first primitive index
    uint picking;
    float depthOffset;
};
ConstantBuffer<Parameters> gPush;

float3 viewPoint(Instance i, float3 local) {
    float4 p = float4(local, 1);
    float3 d = float3(dot(i.x,p), dot(i.y,p), dot(i.z,p));
    return float3(dot(gPush.right.xyz,d), dot(gPush.up.xyz,d), dot(gPush.forward.xyz,d));
}
float2 pixel(float3 p) {
    return gPush.size * 0.5 + float2(p.x,-p.y) * (gPush.right.w / (gPush.up.w > 0 ? 1 : p.z));
}
// Signed side distances stay in view space until both endpoints fit the expanded viewport.
bool clipSide(inout float3 a, inout float3 b, float da, float db) {
    if (da < 0 && db < 0) return false;
    if (da < 0) a = lerp(a,b,da/(da-db));
    else if (db < 0) b = lerp(b,a,db/(db-da));
    return true;
}
bool clipLine(inout float3 a, inout float3 b, float margin) {
    float2 limit = (gPush.size * 0.5 + margin) / gPush.right.w;
    float2 aw = limit * (gPush.up.w > 0 ? 1 : a.z);
    float2 bw = limit * (gPush.up.w > 0 ? 1 : b.z);
    if (all(abs(a.xy) <= aw) && all(abs(b.xy) <= bw)) return true;
    if (!clipSide(a,b,aw.x+a.x,bw.x+b.x)) return false;
    if (!clipSide(a,b,limit.x*(gPush.up.w > 0 ? 1 : a.z)-a.x,limit.x*(gPush.up.w > 0 ? 1 : b.z)-b.x)) return false;
    if (!clipSide(a,b,limit.y*(gPush.up.w > 0 ? 1 : a.z)+a.y,limit.y*(gPush.up.w > 0 ? 1 : b.z)+b.y)) return false;
    return clipSide(a,b,limit.y*(gPush.up.w > 0 ? 1 : a.z)-a.y,limit.y*(gPush.up.w > 0 ? 1 : b.z)-b.y);
}

struct Vertex {
    float4 position : SV_Position;
    nointerpolation float4 ends : TEXCOORD0;
    nointerpolation float4 shape : TEXCOORD1;
    nointerpolation uint4 info : TEXCOORD2;
    float z : TEXCOORD3;
};

[shader("vertex")]
Vertex vsGizmo(uint id : SV_VertexID, uint primitive : SV_InstanceID) {
    static const float2 corners[4] = {float2(-1,-1),float2(1,-1),float2(-1,1),float2(1,1)};
    Primitive p = gPrimitives[(gPush.has >> 3) + primitive];
    Instance i = gPoses[asuint(p.c.w)];
    uint kind = p.meta.x;
    Vertex o = (Vertex)0;
    o.position = float4(2,2,2,1);
    if (i.flags.x == 0 || kind == 6 || (gPush.picking != 0 && (i.flags.y == 0 || p.meta.y == 0))) return o;
    // A selected marker sits on the panel's point grid along with the labels. Standalone pictures include it here.
    bool framed = kind == 4 && p.b.z == 0 && i.flags.z != 0 && (gPush.has & 4u) != 0;
    if ((kind == 3 || kind >= 7 || framed) && gPush.picking == 0) return o;
    float3 a = viewPoint(i,p.a.xyz);
    float3 b = kind == 0 || kind == 1 ? viewPoint(i,p.b.xyz) : a;
    o.info = uint4(kind, asuint(p.b.w), i.flags.y, i.flags.z);
    const float near = 0.05;
    if (kind == 1) {
        float3 v = id == 0 ? a : id == 1 ? b : viewPoint(i,p.c.xyz);
        float w = gPush.up.w > 0 ? 1 : v.z;
        o.position = float4(2*v.xy*gPush.right.w/gPush.size, (v.z-near)*(gPush.up.w > 0 ? 0.0002 : 1), w);
        o.z = v.z;
        return o;
    }
    if (max(a.z,b.z) < near) return o;
    if (a.z < near) a = lerp(a,b,(near-a.z)/(b.z-a.z));
    if (b.z < near) b = lerp(b,a,(near-b.z)/(a.z-b.z));
    if (kind == 0 && !clipLine(a,b,p.a.w*gPush.forward.w*0.5 + 1)) return o;
    float2 x = pixel(a), y = pixel(b);
    float points = gPush.forward.w;
    float radius = p.a.w * 0.5;
    float extra = 0;
    if (kind >= 7) radius = 7;
    if (kind == 2) { radius = 11; extra = float(p.meta.z); }
    if (kind == 3) { x += float2(6,-16)*points; y = x + float2(min(float(p.meta.w)*7,512),0)*points; radius = 8; }
    if (kind == 4 || kind == 5) {
        float d = gPush.up.w > 0 ? max(0.5,2*gPush.up.w) : a.z;
        radius = clamp(p.a.w/d,p.b.x,p.b.y);
        if (kind == 4 && (p.b.z != 0 || i.flags.z == 0)) radius *= 0.5;
        else if (kind == 4) extra = 1;
    }
    float2 dir = y-x;
    dir *= rsqrt(max(dot(dir,dir),1e-8));
    if (dot(dir,dir) < 0.5) dir = float2(1,0);
    float2 corner = corners[id];
    float reach = (radius + (kind == 5 ? 1 : 0))*points + 0.5;
    float2 pos = (corner.x < 0 ? x : y) + (dir*corner.x + float2(-dir.y,dir.x)*corner.y)*reach;
    o.position = float4(pos / gPush.size * float2(2,-2) + float2(-1,1),0.5,1);
    o.ends = float4(x,y);
    o.shape = float4(a.z,b.z,radius*points,extra);
    return o;
}

float segment(float2 q, float2 a, float2 b) {
    float2 d = b-a;
    return length(q-a-d*saturate(dot(q-a,d)/max(dot(d,d),1e-6)));
}
float rectDistance(float2 p, float2 halfSize) {
    float2 d = abs(p)-halfSize;
    return max(d.x,d.y);
}

// Distances in points to the silhouettes of the component badges.
float glyph(float2 q, uint icon) {
    float2 p = abs(q);
    if (icon == 1) {
        float2 t = float2(max(p.x,p.y),min(p.x,p.y));
        return min(length(q)-3.6,min(segment(t,float2(5,0),float2(8,0)),segment(t,3.6,5.7))-0.7);
    }
    if (icon == 2) {
        float2 t = q + float2(0,1.4);
        float bulb = min(length(t)-4.1,rectDistance(q-float2(0,4),float2(2.2,1.1)));
        return min(bulb,min(rectDistance(q-float2(0,6.1),float2(1.6,0.65)),max(abs(length(t)-7)-0.6,t.y+1)));
    }
    if (icon == 3) {
        float lamp = max(p.x-(4.8+q.y*0.38),abs(q.y+4)-2.9);
        return min(lamp,min(segment(float2(p.x,q.y),float2(3.6,0.4),float2(6.6,6.4)),segment(q,float2(0,0.4),float2(0,7.2)))-0.7);
    }
    if (icon == 4) {
        float body = rectDistance(q+float2(2.5,-0.5),float2(4.3,3.3));
        float lens = max(abs(q.x-4)-2.5,abs(q.y-0.5)-1-q.x*0.45);
        return min(min(body,lens),min(length(q+float2(4.5,5.2)),length(q+float2(0.5,5.2)))-2);
    }
    if (icon == 5) {
        float horn = max(abs(q.x+3)-3.6,p.y-max(2.2,5.3+q.x*0.9));
        float2 t = q-float2(1.2,0);
        return min(horn,max(abs(abs(length(t)-4.5)-1.3)-0.7,p.y*0.85-t.x));
    }
    if (icon == 6) return min(min(abs(length(q)-6.2)-0.75,length(q+1.8)-2),max(abs(length(q*float2(0.36,1))-2.2)-0.6,-q.y));
    if (icon == 7) return min(abs(max(p.x,p.y)-5.5)-0.7,min(segment(q,float2(0,-3.5),float2(0,3.2)),segment(float2(p.x,q.y),float2(0,3.4),float2(2.8,0.6)))-0.75);
    return min(p.x,p.y) + 0.36*max(p.x,p.y) - 2.45;
}

float4 shade(Vertex v) {
    uint kind = v.info.x;
    float4 color = float4((v.info.y >> uint4(0,8,16,24)) & 255u)/255.0;
    float points = gPush.forward.w;
    float2 q = v.position.xy-v.ends.xy;
    float2 d = v.ends.zw-v.ends.xy;
    float t = saturate(dot(q,d)/max(dot(d,d),1e-6));
    float z = v.z;
    if (kind != 1) {
        z = gPush.up.w > 0 ? lerp(v.shape.x,v.shape.y,t) : rcp(lerp(rcp(v.shape.x),rcp(v.shape.y),t));
        float dist = length(q-d*t)-v.shape.z;
        if (kind == 5) dist = abs(abs(q.x)+abs(q.y)-v.shape.z)*0.707107-0.75*points;
        if (kind == 4 && v.shape.w != 0) {
            float dotDist = length(q)-v.shape.z*0.5;
            float rimDist = abs(max(abs(q.x),abs(q.y))-v.shape.z+points)-points;
            if (rimDist < dotDist) color.a *= 0.8;
            dist = min(dotDist, rimDist);
        }
        if (kind == 2) {
            uint icon = uint(v.shape.w);
            bool selected = v.info.w != 0;
            float4 rim = selected ? float4(1,0.78,0.24,1) : float4(0.75,0.8,0.88,0.65);
            float4 bg = selected ? float4(0.16,0.15,0.11,0.94) : float4(0.11,0.13,0.16,0.88);
            float4 tint = icon <= 3 ? color : icon == 4 ? float4(0.88,0.93,1,1) : icon == 5 ? float4(0.42,0.86,0.96,1) :
                         icon == 6 ? float4(0.68,0.78,0.92,1) : icon == 7 ? float4(0.82,0.56,0.98,1) : float4(0.46,0.92,0.76,1);
            color = lerp(bg,rim,saturate(dist+(selected ? 1.8 : 1.1)*points+0.5));
            color = lerp(color,tint,saturate(0.5-glyph(q/points,icon)*points));
        }
        color.a *= saturate(0.5-dist);
    }
    if (color.a <= 0 || (gPush.picking != 0 && color.a < 0.12)) discard;
    int2 px = int2(v.position.xy);
    float sceneZ = (gPush.has & 1u) != 0 ? bindless_texture(gPush.depth).Load(int3(px,0)).r : 0;
    float groundZ = (gPush.has & 2u) != 0 ? bindless_texture(gPush.ground).Load(int3(int2(float2(px)*gPush.scale),0)).r : 0;
    if (groundZ > 0 && (sceneZ <= 0 || groundZ < sceneZ)) sceneZ = groundZ;
    if (sceneZ > 0 && z + gPush.depthOffset > sceneZ*1.01 + 0.05) {
        bool marker = kind == 2 || kind == 4 || kind >= 7;
        if (marker && v.info.w == 0) discard;
        if (!marker && gPush.picking != 0) discard;
        if (!marker) color.a *= 0.15;
    }
    return float4(color.rgb*color.a,color.a);
}

[shader("fragment")]
float4 fsGizmo(Vertex v) : SV_Target0 { return shade(v); }

[shader("fragment")]
uint fsGizmoId(Vertex v) : SV_Target0 {
    if (shade(v).a <= 0) discard;
    return v.info.z;
}
