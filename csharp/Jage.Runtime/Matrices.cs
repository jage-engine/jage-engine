using System;
using System.Runtime.CompilerServices;

namespace Jage.Components
{
    /// <summary>The scene's column-major 4x4 matrix (scene/mat4.hpp): m{col * 4 + row}.</summary>
    public partial struct Mat4
    {
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public static Mat4 Identity => new() { m0 = 1, m5 = 1, m10 = 1, m15 = 1 };

        // Column-major indexing. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public float this[int row, int col]
        {
            readonly get => Unsafe.Add(ref Unsafe.AsRef(in m0), Check(col) * 4 + Check(row));
            set => Unsafe.Add(ref m0, Check(col) * 4 + Check(row)) = value;
        }

        // Column-major indexing. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        /// <summary>the elements in storage order (column-major): index = column * 4 + row</summary>
        public float this[int index]
        {
            readonly get { if ((uint)index >= 16u) throw new IndexOutOfRangeException(); return Unsafe.Add(ref Unsafe.AsRef(in m0), index); }
            set { if ((uint)index >= 16u) throw new IndexOutOfRangeException(); Unsafe.Add(ref m0, index) = value; }
        }
        // Column-major indexing. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public readonly Vec4 Column(int column) => new(this[0, Check(column)], this[1, column], this[2, column], this[3, column]);
        // Column-major indexing. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public readonly Vec4 Row(int row) => new(this[Check(row), 0], this[row, 1], this[row, 2], this[row, 3]);
        // Column-major indexing. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public void SetColumn(int column, Vec4 v) { Check(column); this[0, column] = v.x; this[1, column] = v.y; this[2, column] = v.z; this[3, column] = v.w; }
        // Column-major indexing. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public void SetRow(int row, Vec4 v) { Check(row); this[row, 0] = v.x; this[row, 1] = v.y; this[row, 2] = v.z; this[row, 3] = v.w; }
        // Column-major indexing. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        private static int Check(int i) => (uint)i < 4u ? i : throw new IndexOutOfRangeException();

        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        /// <summary>a rotation of `radians` about one axis (right-handed: a positive angle turns y toward z about x)</summary>
        public static Mat4 RotationX(float radians) { float s = RoundedMath.Sin(radians), c = RoundedMath.Cos(radians); var r = Identity; r[1, 1] = c; r[1, 2] = -s; r[2, 1] = s; r[2, 2] = c; return r; }
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public static Mat4 RotationY(float radians) { float s = RoundedMath.Sin(radians), c = RoundedMath.Cos(radians); var r = Identity; r[0, 0] = c; r[0, 2] = s; r[2, 0] = -s; r[2, 2] = c; return r; }
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public static Mat4 RotationZ(float radians) { float s = RoundedMath.Sin(radians), c = RoundedMath.Cos(radians); var r = Identity; r[0, 0] = c; r[0, 1] = -s; r[1, 0] = s; r[1, 1] = c; return r; }

        // source: ahrs-shepperd, own, manual 22 "Matrices, quaternions, bounds and zones"
        /// <summary>the unit quaternion (w &gt;= 0) that looks along column 2 with column 1 up; a mirror is taken out along x</summary>
        public readonly Quat ExtractRotation()
        {
            Quat q = Quat.LookRotation(new Vec3(m8, m9, m10), new Vec3(m4, m5, m6));
            return q.w < 0f ? new Quat(-q.x, -q.y, -q.z, -q.w) : q;
        }

        /// <summary>element by element, as Mat3 and Vec4 compare</summary>
        public static bool operator ==(Mat4 a, Mat4 b)
        {
            for (int i = 0; i < 16; ++i)
                if (a[i] != b[i]) return false;
            return true;
        }
        public static bool operator !=(Mat4 a, Mat4 b) => !(a == b);
        public readonly bool Equals(Mat4 o) => this == o;
        public override readonly bool Equals(object? o) => o is Mat4 m && this == m;
        public override readonly int GetHashCode()
        {
            var h = new HashCode();
            for (int i = 0; i < 16; ++i) h.Add(this[i]);
            return h.ToHashCode();
        }

        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public static Mat4 Translation(Vec3 t) { var r = Identity; r.m12 = t.x; r.m13 = t.y; r.m14 = t.z; return r; }
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public static Mat4 Scale(Vec3 s) { var r = Identity; r.m0 = s.x; r.m5 = s.y; r.m10 = s.z; return r; }
        // source: shoemake1985
        public static Mat4 Rotation(Quat q)
        {
            float x = q.x, y = q.y, z = q.z, w = q.w;
            var r = Identity;
            r[0, 0] = 1 - 2 * (y * y + z * z); r[0, 1] = 2 * (x * y - z * w); r[0, 2] = 2 * (x * z + y * w);
            r[1, 0] = 2 * (x * y + z * w); r[1, 1] = 1 - 2 * (x * x + z * z); r[1, 2] = 2 * (y * z - x * w);
            r[2, 0] = 2 * (x * z - y * w); r[2, 1] = 2 * (y * z + x * w); r[2, 2] = 1 - 2 * (x * x + y * y);
            return r;
        }
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public static Mat4 TRS(Vec3 t, Quat r, Vec3 s) => Translation(t) * Rotation(r) * Scale(s);

        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        /// <summary>Constructors: columns, a rotation (the 3x3 matrix's quaternion formula) and a translation</summary>
        public Mat4(Vec4 c0, Vec4 c1, Vec4 c2, Vec4 c3)
        {
            this = default;
            m0 = c0.x; m1 = c0.y; m2 = c0.z; m3 = c0.w; m4 = c1.x; m5 = c1.y; m6 = c1.z; m7 = c1.w;
            m8 = c2.x; m9 = c2.y; m10 = c2.z; m11 = c2.w; m12 = c3.x; m13 = c3.y; m14 = c3.z; m15 = c3.w;
        }
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public Mat4(Mat3 rotation, Vec3 translation) : this(new Vec4(rotation.c0, 0), new Vec4(rotation.c1, 0), new Vec4(rotation.c2, 0), new Vec4(translation, 1)) { }
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public Mat4(Quat rotation, Vec3 translation) : this(new Mat3(rotation), translation) { }

        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public static Vec4 operator *(Mat4 m, Vec4 v) => new(m.m0 * v.x + m.m4 * v.y + m.m8 * v.z + m.m12 * v.w, m.m1 * v.x + m.m5 * v.y + m.m9 * v.z + m.m13 * v.w,
            m.m2 * v.x + m.m6 * v.y + m.m10 * v.z + m.m14 * v.w, m.m3 * v.x + m.m7 * v.y + m.m11 * v.z + m.m15 * v.w);

        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public static Mat4 operator *(Mat4 a, Mat4 b)
        {
            Mat4 r = default;
            for (int c = 0; c < 4; ++c)
                for (int row = 0; row < 4; ++row)
                {
                    float s = 0;
                    for (int k = 0; k < 4; ++k) s += a[row, k] * b[k, c];
                    r[row, c] = s;
                }
            return r;
        }

        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public readonly Vec3 MultiplyPoint(Vec3 p)
        {
            float x = this[0, 0] * p.x + this[0, 1] * p.y + this[0, 2] * p.z + this[0, 3];
            float y = this[1, 0] * p.x + this[1, 1] * p.y + this[1, 2] * p.z + this[1, 3];
            float z = this[2, 0] * p.x + this[2, 1] * p.y + this[2, 2] * p.z + this[2, 3];
            float w = this[3, 0] * p.x + this[3, 1] * p.y + this[3, 2] * p.z + this[3, 3];
            return w != 0 && w != 1 ? new Vec3(x / w, y / w, z / w) : new Vec3(x, y, z);
        }
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        /// <summary>affine: the bottom row taken as 0, 0, 0, 1</summary>
        public readonly Vec3 MultiplyPointAffine(Vec3 p) => new(this[0, 0] * p.x + this[0, 1] * p.y + this[0, 2] * p.z + this[0, 3],
            this[1, 0] * p.x + this[1, 1] * p.y + this[1, 2] * p.z + this[1, 3], this[2, 0] * p.x + this[2, 1] * p.y + this[2, 2] * p.z + this[2, 3]);
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public readonly Vec3 MultiplyVector(Vec3 v) => new(this[0, 0] * v.x + this[0, 1] * v.y + this[0, 2] * v.z,
            this[1, 0] * v.x + this[1, 1] * v.y + this[1, 2] * v.z, this[2, 0] * v.x + this[2, 1] * v.y + this[2, 2] * v.z);
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public readonly Vec3 Position => new(m12, m13, m14);
        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public readonly Vec3 LossyScale => new(new Vec3(m0, m1, m2).Length, new Vec3(m4, m5, m6).Length, new Vec3(m8, m9, m10).Length);

        // Column-major matrix algebra. source: own, manual 22 "Matrices, quaternions, bounds and zones"
        public readonly Mat4 Transposed
        {
            get
            {
                Mat4 r = default;
                for (int c = 0; c < 4; ++c) for (int row = 0; row < 4; ++row) r[row, c] = this[c, row];
                return r;
            }
        }

        /// <summary>the general inverse (cofactors); a singular matrix gives the zero matrix</summary>
        // source: mesa-glu
        public readonly Mat4 Inverse
        {
            get
            {
                Span<float> a = stackalloc float[16];
                for (int i = 0; i < 16; ++i) a[i] = Unsafe.Add(ref Unsafe.AsRef(in m0), i);
                Span<float> inv = stackalloc float[16];
                inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
                inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
                inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
                inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
                inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
                inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
                inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
                inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
                inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
                inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
                inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
                inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
                inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
                inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
                inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
                inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
                float det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
                Mat4 r = default;
                if (det == 0) return r;
                float d = 1f / det;
                for (int i = 0; i < 16; ++i) Unsafe.Add(ref r.m0, i) = inv[i] * d;
                return r;
            }
        }
    }
}
