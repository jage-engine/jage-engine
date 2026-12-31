// Component permutations. source: own, manual 22 "Math"

// Every swizzle of Vec2, Vec3 and Vec4: two, three or four components in any order, settable when none repeats.
namespace Jage
{
    public partial struct Vec2
    {
        public readonly Vec2 xx => new(x, x);
        public Vec2 xy { readonly get => new(x, y); set { x = value.x; y = value.y; } }
        public Vec2 yx { readonly get => new(y, x); set { y = value.x; x = value.y; } }
        public readonly Vec2 yy => new(y, y);
        public readonly Vec3 xxx => new(x, x, x);
        public readonly Vec3 xxy => new(x, x, y);
        public readonly Vec3 xyx => new(x, y, x);
        public readonly Vec3 xyy => new(x, y, y);
        public readonly Vec3 yxx => new(y, x, x);
        public readonly Vec3 yxy => new(y, x, y);
        public readonly Vec3 yyx => new(y, y, x);
        public readonly Vec3 yyy => new(y, y, y);
        public readonly Vec4 xxxx => new(x, x, x, x);
        public readonly Vec4 xxxy => new(x, x, x, y);
        public readonly Vec4 xxyx => new(x, x, y, x);
        public readonly Vec4 xxyy => new(x, x, y, y);
        public readonly Vec4 xyxx => new(x, y, x, x);
        public readonly Vec4 xyxy => new(x, y, x, y);
        public readonly Vec4 xyyx => new(x, y, y, x);
        public readonly Vec4 xyyy => new(x, y, y, y);
        public readonly Vec4 yxxx => new(y, x, x, x);
        public readonly Vec4 yxxy => new(y, x, x, y);
        public readonly Vec4 yxyx => new(y, x, y, x);
        public readonly Vec4 yxyy => new(y, x, y, y);
        public readonly Vec4 yyxx => new(y, y, x, x);
        public readonly Vec4 yyxy => new(y, y, x, y);
        public readonly Vec4 yyyx => new(y, y, y, x);
        public readonly Vec4 yyyy => new(y, y, y, y);
    }
    public partial struct Vec3
    {
        public readonly Vec2 xx => new(x, x);
        public Vec2 xy { readonly get => new(x, y); set { x = value.x; y = value.y; } }
        public Vec2 xz { readonly get => new(x, z); set { x = value.x; z = value.y; } }
        public Vec2 yx { readonly get => new(y, x); set { y = value.x; x = value.y; } }
        public readonly Vec2 yy => new(y, y);
        public Vec2 yz { readonly get => new(y, z); set { y = value.x; z = value.y; } }
        public Vec2 zx { readonly get => new(z, x); set { z = value.x; x = value.y; } }
        public Vec2 zy { readonly get => new(z, y); set { z = value.x; y = value.y; } }
        public readonly Vec2 zz => new(z, z);
        public readonly Vec3 xxx => new(x, x, x);
        public readonly Vec3 xxy => new(x, x, y);
        public readonly Vec3 xxz => new(x, x, z);
        public readonly Vec3 xyx => new(x, y, x);
        public readonly Vec3 xyy => new(x, y, y);
        public Vec3 xyz { readonly get => new(x, y, z); set { x = value.x; y = value.y; z = value.z; } }
        public readonly Vec3 xzx => new(x, z, x);
        public Vec3 xzy { readonly get => new(x, z, y); set { x = value.x; z = value.y; y = value.z; } }
        public readonly Vec3 xzz => new(x, z, z);
        public readonly Vec3 yxx => new(y, x, x);
        public readonly Vec3 yxy => new(y, x, y);
        public Vec3 yxz { readonly get => new(y, x, z); set { y = value.x; x = value.y; z = value.z; } }
        public readonly Vec3 yyx => new(y, y, x);
        public readonly Vec3 yyy => new(y, y, y);
        public readonly Vec3 yyz => new(y, y, z);
        public Vec3 yzx { readonly get => new(y, z, x); set { y = value.x; z = value.y; x = value.z; } }
        public readonly Vec3 yzy => new(y, z, y);
        public readonly Vec3 yzz => new(y, z, z);
        public readonly Vec3 zxx => new(z, x, x);
        public Vec3 zxy { readonly get => new(z, x, y); set { z = value.x; x = value.y; y = value.z; } }
        public readonly Vec3 zxz => new(z, x, z);
        public Vec3 zyx { readonly get => new(z, y, x); set { z = value.x; y = value.y; x = value.z; } }
        public readonly Vec3 zyy => new(z, y, y);
        public readonly Vec3 zyz => new(z, y, z);
        public readonly Vec3 zzx => new(z, z, x);
        public readonly Vec3 zzy => new(z, z, y);
        public readonly Vec3 zzz => new(z, z, z);
        public readonly Vec4 xxxx => new(x, x, x, x);
        public readonly Vec4 xxxy => new(x, x, x, y);
        public readonly Vec4 xxxz => new(x, x, x, z);
        public readonly Vec4 xxyx => new(x, x, y, x);
        public readonly Vec4 xxyy => new(x, x, y, y);
        public readonly Vec4 xxyz => new(x, x, y, z);
        public readonly Vec4 xxzx => new(x, x, z, x);
        public readonly Vec4 xxzy => new(x, x, z, y);
        public readonly Vec4 xxzz => new(x, x, z, z);
        public readonly Vec4 xyxx => new(x, y, x, x);
        public readonly Vec4 xyxy => new(x, y, x, y);
        public readonly Vec4 xyxz => new(x, y, x, z);
        public readonly Vec4 xyyx => new(x, y, y, x);
        public readonly Vec4 xyyy => new(x, y, y, y);
        public readonly Vec4 xyyz => new(x, y, y, z);
        public readonly Vec4 xyzx => new(x, y, z, x);
        public readonly Vec4 xyzy => new(x, y, z, y);
        public readonly Vec4 xyzz => new(x, y, z, z);
        public readonly Vec4 xzxx => new(x, z, x, x);
        public readonly Vec4 xzxy => new(x, z, x, y);
        public readonly Vec4 xzxz => new(x, z, x, z);
        public readonly Vec4 xzyx => new(x, z, y, x);
        public readonly Vec4 xzyy => new(x, z, y, y);
        public readonly Vec4 xzyz => new(x, z, y, z);
        public readonly Vec4 xzzx => new(x, z, z, x);
        public readonly Vec4 xzzy => new(x, z, z, y);
        public readonly Vec4 xzzz => new(x, z, z, z);
        public readonly Vec4 yxxx => new(y, x, x, x);
        public readonly Vec4 yxxy => new(y, x, x, y);
        public readonly Vec4 yxxz => new(y, x, x, z);
        public readonly Vec4 yxyx => new(y, x, y, x);
        public readonly Vec4 yxyy => new(y, x, y, y);
        public readonly Vec4 yxyz => new(y, x, y, z);
        public readonly Vec4 yxzx => new(y, x, z, x);
        public readonly Vec4 yxzy => new(y, x, z, y);
        public readonly Vec4 yxzz => new(y, x, z, z);
        public readonly Vec4 yyxx => new(y, y, x, x);
        public readonly Vec4 yyxy => new(y, y, x, y);
        public readonly Vec4 yyxz => new(y, y, x, z);
        public readonly Vec4 yyyx => new(y, y, y, x);
        public readonly Vec4 yyyy => new(y, y, y, y);
        public readonly Vec4 yyyz => new(y, y, y, z);
        public readonly Vec4 yyzx => new(y, y, z, x);
        public readonly Vec4 yyzy => new(y, y, z, y);
        public readonly Vec4 yyzz => new(y, y, z, z);
        public readonly Vec4 yzxx => new(y, z, x, x);
        public readonly Vec4 yzxy => new(y, z, x, y);
        public readonly Vec4 yzxz => new(y, z, x, z);
        public readonly Vec4 yzyx => new(y, z, y, x);
        public readonly Vec4 yzyy => new(y, z, y, y);
        public readonly Vec4 yzyz => new(y, z, y, z);
        public readonly Vec4 yzzx => new(y, z, z, x);
        public readonly Vec4 yzzy => new(y, z, z, y);
        public readonly Vec4 yzzz => new(y, z, z, z);
        public readonly Vec4 zxxx => new(z, x, x, x);
        public readonly Vec4 zxxy => new(z, x, x, y);
        public readonly Vec4 zxxz => new(z, x, x, z);
        public readonly Vec4 zxyx => new(z, x, y, x);
        public readonly Vec4 zxyy => new(z, x, y, y);
        public readonly Vec4 zxyz => new(z, x, y, z);
        public readonly Vec4 zxzx => new(z, x, z, x);
        public readonly Vec4 zxzy => new(z, x, z, y);
        public readonly Vec4 zxzz => new(z, x, z, z);
        public readonly Vec4 zyxx => new(z, y, x, x);
        public readonly Vec4 zyxy => new(z, y, x, y);
        public readonly Vec4 zyxz => new(z, y, x, z);
        public readonly Vec4 zyyx => new(z, y, y, x);
        public readonly Vec4 zyyy => new(z, y, y, y);
        public readonly Vec4 zyyz => new(z, y, y, z);
        public readonly Vec4 zyzx => new(z, y, z, x);
        public readonly Vec4 zyzy => new(z, y, z, y);
        public readonly Vec4 zyzz => new(z, y, z, z);
        public readonly Vec4 zzxx => new(z, z, x, x);
        public readonly Vec4 zzxy => new(z, z, x, y);
        public readonly Vec4 zzxz => new(z, z, x, z);
        public readonly Vec4 zzyx => new(z, z, y, x);
        public readonly Vec4 zzyy => new(z, z, y, y);
        public readonly Vec4 zzyz => new(z, z, y, z);
        public readonly Vec4 zzzx => new(z, z, z, x);
        public readonly Vec4 zzzy => new(z, z, z, y);
        public readonly Vec4 zzzz => new(z, z, z, z);
    }
    public partial struct Vec4
    {
        public readonly Vec2 xx => new(x, x);
        public Vec2 xy { readonly get => new(x, y); set { x = value.x; y = value.y; } }
        public Vec2 xz { readonly get => new(x, z); set { x = value.x; z = value.y; } }
        public Vec2 xw { readonly get => new(x, w); set { x = value.x; w = value.y; } }
        public Vec2 yx { readonly get => new(y, x); set { y = value.x; x = value.y; } }
        public readonly Vec2 yy => new(y, y);
        public Vec2 yz { readonly get => new(y, z); set { y = value.x; z = value.y; } }
        public Vec2 yw { readonly get => new(y, w); set { y = value.x; w = value.y; } }
        public Vec2 zx { readonly get => new(z, x); set { z = value.x; x = value.y; } }
        public Vec2 zy { readonly get => new(z, y); set { z = value.x; y = value.y; } }
        public readonly Vec2 zz => new(z, z);
        public Vec2 zw { readonly get => new(z, w); set { z = value.x; w = value.y; } }
        public Vec2 wx { readonly get => new(w, x); set { w = value.x; x = value.y; } }
        public Vec2 wy { readonly get => new(w, y); set { w = value.x; y = value.y; } }
        public Vec2 wz { readonly get => new(w, z); set { w = value.x; z = value.y; } }
        public readonly Vec2 ww => new(w, w);
        public readonly Vec3 xxx => new(x, x, x);
        public readonly Vec3 xxy => new(x, x, y);
        public readonly Vec3 xxz => new(x, x, z);
        public readonly Vec3 xxw => new(x, x, w);
        public readonly Vec3 xyx => new(x, y, x);
        public readonly Vec3 xyy => new(x, y, y);
        public Vec3 xyz { readonly get => new(x, y, z); set { x = value.x; y = value.y; z = value.z; } }
        public Vec3 xyw { readonly get => new(x, y, w); set { x = value.x; y = value.y; w = value.z; } }
        public readonly Vec3 xzx => new(x, z, x);
        public Vec3 xzy { readonly get => new(x, z, y); set { x = value.x; z = value.y; y = value.z; } }
        public readonly Vec3 xzz => new(x, z, z);
        public Vec3 xzw { readonly get => new(x, z, w); set { x = value.x; z = value.y; w = value.z; } }
        public readonly Vec3 xwx => new(x, w, x);
        public Vec3 xwy { readonly get => new(x, w, y); set { x = value.x; w = value.y; y = value.z; } }
        public Vec3 xwz { readonly get => new(x, w, z); set { x = value.x; w = value.y; z = value.z; } }
        public readonly Vec3 xww => new(x, w, w);
        public readonly Vec3 yxx => new(y, x, x);
        public readonly Vec3 yxy => new(y, x, y);
        public Vec3 yxz { readonly get => new(y, x, z); set { y = value.x; x = value.y; z = value.z; } }
        public Vec3 yxw { readonly get => new(y, x, w); set { y = value.x; x = value.y; w = value.z; } }
        public readonly Vec3 yyx => new(y, y, x);
        public readonly Vec3 yyy => new(y, y, y);
        public readonly Vec3 yyz => new(y, y, z);
        public readonly Vec3 yyw => new(y, y, w);
        public Vec3 yzx { readonly get => new(y, z, x); set { y = value.x; z = value.y; x = value.z; } }
        public readonly Vec3 yzy => new(y, z, y);
        public readonly Vec3 yzz => new(y, z, z);
        public Vec3 yzw { readonly get => new(y, z, w); set { y = value.x; z = value.y; w = value.z; } }
        public Vec3 ywx { readonly get => new(y, w, x); set { y = value.x; w = value.y; x = value.z; } }
        public readonly Vec3 ywy => new(y, w, y);
        public Vec3 ywz { readonly get => new(y, w, z); set { y = value.x; w = value.y; z = value.z; } }
        public readonly Vec3 yww => new(y, w, w);
        public readonly Vec3 zxx => new(z, x, x);
        public Vec3 zxy { readonly get => new(z, x, y); set { z = value.x; x = value.y; y = value.z; } }
        public readonly Vec3 zxz => new(z, x, z);
        public Vec3 zxw { readonly get => new(z, x, w); set { z = value.x; x = value.y; w = value.z; } }
        public Vec3 zyx { readonly get => new(z, y, x); set { z = value.x; y = value.y; x = value.z; } }
        public readonly Vec3 zyy => new(z, y, y);
        public readonly Vec3 zyz => new(z, y, z);
        public Vec3 zyw { readonly get => new(z, y, w); set { z = value.x; y = value.y; w = value.z; } }
        public readonly Vec3 zzx => new(z, z, x);
        public readonly Vec3 zzy => new(z, z, y);
        public readonly Vec3 zzz => new(z, z, z);
        public readonly Vec3 zzw => new(z, z, w);
        public Vec3 zwx { readonly get => new(z, w, x); set { z = value.x; w = value.y; x = value.z; } }
        public Vec3 zwy { readonly get => new(z, w, y); set { z = value.x; w = value.y; y = value.z; } }
        public readonly Vec3 zwz => new(z, w, z);
        public readonly Vec3 zww => new(z, w, w);
        public readonly Vec3 wxx => new(w, x, x);
        public Vec3 wxy { readonly get => new(w, x, y); set { w = value.x; x = value.y; y = value.z; } }
        public Vec3 wxz { readonly get => new(w, x, z); set { w = value.x; x = value.y; z = value.z; } }
        public readonly Vec3 wxw => new(w, x, w);
        public Vec3 wyx { readonly get => new(w, y, x); set { w = value.x; y = value.y; x = value.z; } }
        public readonly Vec3 wyy => new(w, y, y);
        public Vec3 wyz { readonly get => new(w, y, z); set { w = value.x; y = value.y; z = value.z; } }
        public readonly Vec3 wyw => new(w, y, w);
        public Vec3 wzx { readonly get => new(w, z, x); set { w = value.x; z = value.y; x = value.z; } }
        public Vec3 wzy { readonly get => new(w, z, y); set { w = value.x; z = value.y; y = value.z; } }
        public readonly Vec3 wzz => new(w, z, z);
        public readonly Vec3 wzw => new(w, z, w);
        public readonly Vec3 wwx => new(w, w, x);
        public readonly Vec3 wwy => new(w, w, y);
        public readonly Vec3 wwz => new(w, w, z);
        public readonly Vec3 www => new(w, w, w);
        public readonly Vec4 xxxx => new(x, x, x, x);
        public readonly Vec4 xxxy => new(x, x, x, y);
        public readonly Vec4 xxxz => new(x, x, x, z);
        public readonly Vec4 xxxw => new(x, x, x, w);
        public readonly Vec4 xxyx => new(x, x, y, x);
        public readonly Vec4 xxyy => new(x, x, y, y);
        public readonly Vec4 xxyz => new(x, x, y, z);
        public readonly Vec4 xxyw => new(x, x, y, w);
        public readonly Vec4 xxzx => new(x, x, z, x);
        public readonly Vec4 xxzy => new(x, x, z, y);
        public readonly Vec4 xxzz => new(x, x, z, z);
        public readonly Vec4 xxzw => new(x, x, z, w);
        public readonly Vec4 xxwx => new(x, x, w, x);
        public readonly Vec4 xxwy => new(x, x, w, y);
        public readonly Vec4 xxwz => new(x, x, w, z);
        public readonly Vec4 xxww => new(x, x, w, w);
        public readonly Vec4 xyxx => new(x, y, x, x);
        public readonly Vec4 xyxy => new(x, y, x, y);
        public readonly Vec4 xyxz => new(x, y, x, z);
        public readonly Vec4 xyxw => new(x, y, x, w);
        public readonly Vec4 xyyx => new(x, y, y, x);
        public readonly Vec4 xyyy => new(x, y, y, y);
        public readonly Vec4 xyyz => new(x, y, y, z);
        public readonly Vec4 xyyw => new(x, y, y, w);
        public readonly Vec4 xyzx => new(x, y, z, x);
        public readonly Vec4 xyzy => new(x, y, z, y);
        public readonly Vec4 xyzz => new(x, y, z, z);
        public Vec4 xyzw { readonly get => new(x, y, z, w); set { x = value.x; y = value.y; z = value.z; w = value.w; } }
        public readonly Vec4 xywx => new(x, y, w, x);
        public readonly Vec4 xywy => new(x, y, w, y);
        public Vec4 xywz { readonly get => new(x, y, w, z); set { x = value.x; y = value.y; w = value.z; z = value.w; } }
        public readonly Vec4 xyww => new(x, y, w, w);
        public readonly Vec4 xzxx => new(x, z, x, x);
        public readonly Vec4 xzxy => new(x, z, x, y);
        public readonly Vec4 xzxz => new(x, z, x, z);
        public readonly Vec4 xzxw => new(x, z, x, w);
        public readonly Vec4 xzyx => new(x, z, y, x);
        public readonly Vec4 xzyy => new(x, z, y, y);
        public readonly Vec4 xzyz => new(x, z, y, z);
        public Vec4 xzyw { readonly get => new(x, z, y, w); set { x = value.x; z = value.y; y = value.z; w = value.w; } }
        public readonly Vec4 xzzx => new(x, z, z, x);
        public readonly Vec4 xzzy => new(x, z, z, y);
        public readonly Vec4 xzzz => new(x, z, z, z);
        public readonly Vec4 xzzw => new(x, z, z, w);
        public readonly Vec4 xzwx => new(x, z, w, x);
        public Vec4 xzwy { readonly get => new(x, z, w, y); set { x = value.x; z = value.y; w = value.z; y = value.w; } }
        public readonly Vec4 xzwz => new(x, z, w, z);
        public readonly Vec4 xzww => new(x, z, w, w);
        public readonly Vec4 xwxx => new(x, w, x, x);
        public readonly Vec4 xwxy => new(x, w, x, y);
        public readonly Vec4 xwxz => new(x, w, x, z);
        public readonly Vec4 xwxw => new(x, w, x, w);
        public readonly Vec4 xwyx => new(x, w, y, x);
        public readonly Vec4 xwyy => new(x, w, y, y);
        public Vec4 xwyz { readonly get => new(x, w, y, z); set { x = value.x; w = value.y; y = value.z; z = value.w; } }
        public readonly Vec4 xwyw => new(x, w, y, w);
        public readonly Vec4 xwzx => new(x, w, z, x);
        public Vec4 xwzy { readonly get => new(x, w, z, y); set { x = value.x; w = value.y; z = value.z; y = value.w; } }
        public readonly Vec4 xwzz => new(x, w, z, z);
        public readonly Vec4 xwzw => new(x, w, z, w);
        public readonly Vec4 xwwx => new(x, w, w, x);
        public readonly Vec4 xwwy => new(x, w, w, y);
        public readonly Vec4 xwwz => new(x, w, w, z);
        public readonly Vec4 xwww => new(x, w, w, w);
        public readonly Vec4 yxxx => new(y, x, x, x);
        public readonly Vec4 yxxy => new(y, x, x, y);
        public readonly Vec4 yxxz => new(y, x, x, z);
        public readonly Vec4 yxxw => new(y, x, x, w);
        public readonly Vec4 yxyx => new(y, x, y, x);
        public readonly Vec4 yxyy => new(y, x, y, y);
        public readonly Vec4 yxyz => new(y, x, y, z);
        public readonly Vec4 yxyw => new(y, x, y, w);
        public readonly Vec4 yxzx => new(y, x, z, x);
        public readonly Vec4 yxzy => new(y, x, z, y);
        public readonly Vec4 yxzz => new(y, x, z, z);
        public Vec4 yxzw { readonly get => new(y, x, z, w); set { y = value.x; x = value.y; z = value.z; w = value.w; } }
        public readonly Vec4 yxwx => new(y, x, w, x);
        public readonly Vec4 yxwy => new(y, x, w, y);
        public Vec4 yxwz { readonly get => new(y, x, w, z); set { y = value.x; x = value.y; w = value.z; z = value.w; } }
        public readonly Vec4 yxww => new(y, x, w, w);
        public readonly Vec4 yyxx => new(y, y, x, x);
        public readonly Vec4 yyxy => new(y, y, x, y);
        public readonly Vec4 yyxz => new(y, y, x, z);
        public readonly Vec4 yyxw => new(y, y, x, w);
        public readonly Vec4 yyyx => new(y, y, y, x);
        public readonly Vec4 yyyy => new(y, y, y, y);
        public readonly Vec4 yyyz => new(y, y, y, z);
        public readonly Vec4 yyyw => new(y, y, y, w);
        public readonly Vec4 yyzx => new(y, y, z, x);
        public readonly Vec4 yyzy => new(y, y, z, y);
        public readonly Vec4 yyzz => new(y, y, z, z);
        public readonly Vec4 yyzw => new(y, y, z, w);
        public readonly Vec4 yywx => new(y, y, w, x);
        public readonly Vec4 yywy => new(y, y, w, y);
        public readonly Vec4 yywz => new(y, y, w, z);
        public readonly Vec4 yyww => new(y, y, w, w);
        public readonly Vec4 yzxx => new(y, z, x, x);
        public readonly Vec4 yzxy => new(y, z, x, y);
        public readonly Vec4 yzxz => new(y, z, x, z);
        public Vec4 yzxw { readonly get => new(y, z, x, w); set { y = value.x; z = value.y; x = value.z; w = value.w; } }
        public readonly Vec4 yzyx => new(y, z, y, x);
        public readonly Vec4 yzyy => new(y, z, y, y);
        public readonly Vec4 yzyz => new(y, z, y, z);
        public readonly Vec4 yzyw => new(y, z, y, w);
        public readonly Vec4 yzzx => new(y, z, z, x);
        public readonly Vec4 yzzy => new(y, z, z, y);
        public readonly Vec4 yzzz => new(y, z, z, z);
        public readonly Vec4 yzzw => new(y, z, z, w);
        public Vec4 yzwx { readonly get => new(y, z, w, x); set { y = value.x; z = value.y; w = value.z; x = value.w; } }
        public readonly Vec4 yzwy => new(y, z, w, y);
        public readonly Vec4 yzwz => new(y, z, w, z);
        public readonly Vec4 yzww => new(y, z, w, w);
        public readonly Vec4 ywxx => new(y, w, x, x);
        public readonly Vec4 ywxy => new(y, w, x, y);
        public Vec4 ywxz { readonly get => new(y, w, x, z); set { y = value.x; w = value.y; x = value.z; z = value.w; } }
        public readonly Vec4 ywxw => new(y, w, x, w);
        public readonly Vec4 ywyx => new(y, w, y, x);
        public readonly Vec4 ywyy => new(y, w, y, y);
        public readonly Vec4 ywyz => new(y, w, y, z);
        public readonly Vec4 ywyw => new(y, w, y, w);
        public Vec4 ywzx { readonly get => new(y, w, z, x); set { y = value.x; w = value.y; z = value.z; x = value.w; } }
        public readonly Vec4 ywzy => new(y, w, z, y);
        public readonly Vec4 ywzz => new(y, w, z, z);
        public readonly Vec4 ywzw => new(y, w, z, w);
        public readonly Vec4 ywwx => new(y, w, w, x);
        public readonly Vec4 ywwy => new(y, w, w, y);
        public readonly Vec4 ywwz => new(y, w, w, z);
        public readonly Vec4 ywww => new(y, w, w, w);
        public readonly Vec4 zxxx => new(z, x, x, x);
        public readonly Vec4 zxxy => new(z, x, x, y);
        public readonly Vec4 zxxz => new(z, x, x, z);
        public readonly Vec4 zxxw => new(z, x, x, w);
        public readonly Vec4 zxyx => new(z, x, y, x);
        public readonly Vec4 zxyy => new(z, x, y, y);
        public readonly Vec4 zxyz => new(z, x, y, z);
        public Vec4 zxyw { readonly get => new(z, x, y, w); set { z = value.x; x = value.y; y = value.z; w = value.w; } }
        public readonly Vec4 zxzx => new(z, x, z, x);
        public readonly Vec4 zxzy => new(z, x, z, y);
        public readonly Vec4 zxzz => new(z, x, z, z);
        public readonly Vec4 zxzw => new(z, x, z, w);
        public readonly Vec4 zxwx => new(z, x, w, x);
        public Vec4 zxwy { readonly get => new(z, x, w, y); set { z = value.x; x = value.y; w = value.z; y = value.w; } }
        public readonly Vec4 zxwz => new(z, x, w, z);
        public readonly Vec4 zxww => new(z, x, w, w);
        public readonly Vec4 zyxx => new(z, y, x, x);
        public readonly Vec4 zyxy => new(z, y, x, y);
        public readonly Vec4 zyxz => new(z, y, x, z);
        public Vec4 zyxw { readonly get => new(z, y, x, w); set { z = value.x; y = value.y; x = value.z; w = value.w; } }
        public readonly Vec4 zyyx => new(z, y, y, x);
        public readonly Vec4 zyyy => new(z, y, y, y);
        public readonly Vec4 zyyz => new(z, y, y, z);
        public readonly Vec4 zyyw => new(z, y, y, w);
        public readonly Vec4 zyzx => new(z, y, z, x);
        public readonly Vec4 zyzy => new(z, y, z, y);
        public readonly Vec4 zyzz => new(z, y, z, z);
        public readonly Vec4 zyzw => new(z, y, z, w);
        public Vec4 zywx { readonly get => new(z, y, w, x); set { z = value.x; y = value.y; w = value.z; x = value.w; } }
        public readonly Vec4 zywy => new(z, y, w, y);
        public readonly Vec4 zywz => new(z, y, w, z);
        public readonly Vec4 zyww => new(z, y, w, w);
        public readonly Vec4 zzxx => new(z, z, x, x);
        public readonly Vec4 zzxy => new(z, z, x, y);
        public readonly Vec4 zzxz => new(z, z, x, z);
        public readonly Vec4 zzxw => new(z, z, x, w);
        public readonly Vec4 zzyx => new(z, z, y, x);
        public readonly Vec4 zzyy => new(z, z, y, y);
        public readonly Vec4 zzyz => new(z, z, y, z);
        public readonly Vec4 zzyw => new(z, z, y, w);
        public readonly Vec4 zzzx => new(z, z, z, x);
        public readonly Vec4 zzzy => new(z, z, z, y);
        public readonly Vec4 zzzz => new(z, z, z, z);
        public readonly Vec4 zzzw => new(z, z, z, w);
        public readonly Vec4 zzwx => new(z, z, w, x);
        public readonly Vec4 zzwy => new(z, z, w, y);
        public readonly Vec4 zzwz => new(z, z, w, z);
        public readonly Vec4 zzww => new(z, z, w, w);
        public readonly Vec4 zwxx => new(z, w, x, x);
        public Vec4 zwxy { readonly get => new(z, w, x, y); set { z = value.x; w = value.y; x = value.z; y = value.w; } }
        public readonly Vec4 zwxz => new(z, w, x, z);
        public readonly Vec4 zwxw => new(z, w, x, w);
        public Vec4 zwyx { readonly get => new(z, w, y, x); set { z = value.x; w = value.y; y = value.z; x = value.w; } }
        public readonly Vec4 zwyy => new(z, w, y, y);
        public readonly Vec4 zwyz => new(z, w, y, z);
        public readonly Vec4 zwyw => new(z, w, y, w);
        public readonly Vec4 zwzx => new(z, w, z, x);
        public readonly Vec4 zwzy => new(z, w, z, y);
        public readonly Vec4 zwzz => new(z, w, z, z);
        public readonly Vec4 zwzw => new(z, w, z, w);
        public readonly Vec4 zwwx => new(z, w, w, x);
        public readonly Vec4 zwwy => new(z, w, w, y);
        public readonly Vec4 zwwz => new(z, w, w, z);
        public readonly Vec4 zwww => new(z, w, w, w);
        public readonly Vec4 wxxx => new(w, x, x, x);
        public readonly Vec4 wxxy => new(w, x, x, y);
        public readonly Vec4 wxxz => new(w, x, x, z);
        public readonly Vec4 wxxw => new(w, x, x, w);
        public readonly Vec4 wxyx => new(w, x, y, x);
        public readonly Vec4 wxyy => new(w, x, y, y);
        public Vec4 wxyz { readonly get => new(w, x, y, z); set { w = value.x; x = value.y; y = value.z; z = value.w; } }
        public readonly Vec4 wxyw => new(w, x, y, w);
        public readonly Vec4 wxzx => new(w, x, z, x);
        public Vec4 wxzy { readonly get => new(w, x, z, y); set { w = value.x; x = value.y; z = value.z; y = value.w; } }
        public readonly Vec4 wxzz => new(w, x, z, z);
        public readonly Vec4 wxzw => new(w, x, z, w);
        public readonly Vec4 wxwx => new(w, x, w, x);
        public readonly Vec4 wxwy => new(w, x, w, y);
        public readonly Vec4 wxwz => new(w, x, w, z);
        public readonly Vec4 wxww => new(w, x, w, w);
        public readonly Vec4 wyxx => new(w, y, x, x);
        public readonly Vec4 wyxy => new(w, y, x, y);
        public Vec4 wyxz { readonly get => new(w, y, x, z); set { w = value.x; y = value.y; x = value.z; z = value.w; } }
        public readonly Vec4 wyxw => new(w, y, x, w);
        public readonly Vec4 wyyx => new(w, y, y, x);
        public readonly Vec4 wyyy => new(w, y, y, y);
        public readonly Vec4 wyyz => new(w, y, y, z);
        public readonly Vec4 wyyw => new(w, y, y, w);
        public Vec4 wyzx { readonly get => new(w, y, z, x); set { w = value.x; y = value.y; z = value.z; x = value.w; } }
        public readonly Vec4 wyzy => new(w, y, z, y);
        public readonly Vec4 wyzz => new(w, y, z, z);
        public readonly Vec4 wyzw => new(w, y, z, w);
        public readonly Vec4 wywx => new(w, y, w, x);
        public readonly Vec4 wywy => new(w, y, w, y);
        public readonly Vec4 wywz => new(w, y, w, z);
        public readonly Vec4 wyww => new(w, y, w, w);
        public readonly Vec4 wzxx => new(w, z, x, x);
        public Vec4 wzxy { readonly get => new(w, z, x, y); set { w = value.x; z = value.y; x = value.z; y = value.w; } }
        public readonly Vec4 wzxz => new(w, z, x, z);
        public readonly Vec4 wzxw => new(w, z, x, w);
        public Vec4 wzyx { readonly get => new(w, z, y, x); set { w = value.x; z = value.y; y = value.z; x = value.w; } }
        public readonly Vec4 wzyy => new(w, z, y, y);
        public readonly Vec4 wzyz => new(w, z, y, z);
        public readonly Vec4 wzyw => new(w, z, y, w);
        public readonly Vec4 wzzx => new(w, z, z, x);
        public readonly Vec4 wzzy => new(w, z, z, y);
        public readonly Vec4 wzzz => new(w, z, z, z);
        public readonly Vec4 wzzw => new(w, z, z, w);
        public readonly Vec4 wzwx => new(w, z, w, x);
        public readonly Vec4 wzwy => new(w, z, w, y);
        public readonly Vec4 wzwz => new(w, z, w, z);
        public readonly Vec4 wzww => new(w, z, w, w);
        public readonly Vec4 wwxx => new(w, w, x, x);
        public readonly Vec4 wwxy => new(w, w, x, y);
        public readonly Vec4 wwxz => new(w, w, x, z);
        public readonly Vec4 wwxw => new(w, w, x, w);
        public readonly Vec4 wwyx => new(w, w, y, x);
        public readonly Vec4 wwyy => new(w, w, y, y);
        public readonly Vec4 wwyz => new(w, w, y, z);
        public readonly Vec4 wwyw => new(w, w, y, w);
        public readonly Vec4 wwzx => new(w, w, z, x);
        public readonly Vec4 wwzy => new(w, w, z, y);
        public readonly Vec4 wwzz => new(w, w, z, z);
        public readonly Vec4 wwzw => new(w, w, z, w);
        public readonly Vec4 wwwx => new(w, w, w, x);
        public readonly Vec4 wwwy => new(w, w, w, y);
        public readonly Vec4 wwwz => new(w, w, w, z);
        public readonly Vec4 wwww => new(w, w, w, w);
    }
}
