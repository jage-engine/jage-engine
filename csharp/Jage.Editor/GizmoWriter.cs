// source: own, manual 14 "Scene gizmos and camera preview"
using System;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace Jage.Editor
{
    /// <summary>Draw edges or filled triangles.</summary>
    public enum GizmoFill
    {
        /// <summary>Draw edges.</summary>
        Wire,
        /// <summary>Draw faces.</summary>
        Solid
    }

    /// <summary>Scene badge images.</summary>
    public enum GizmoIcon : uint
    {
        /// <summary>Directional light.</summary>
        Directional = 1,
        /// <summary>Point light.</summary>
        Point,
        /// <summary>Spot light.</summary>
        Spot,
        /// <summary>Camera.</summary>
        Camera,
        /// <summary>Audio source.</summary>
        Audio,
        /// <summary>Reflection probe.</summary>
        Probe,
        /// <summary>Decal.</summary>
        Decal,
        /// <summary>Effect.</summary>
        Effect
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct GizmoPrimitive
    {
        internal Vec3 A;
        internal float Width;
        internal Vec3 B;
        internal uint Rgba;
        internal Vec3 C;
        internal int Row;
        internal uint Kind, Pickable, First, Size;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal unsafe struct GizmoOutput
    {
        internal GizmoPrimitive* Data;
        internal byte* Text;
        internal uint Capacity, Bytes, Count, Used;
        internal int Row;
        internal uint Rgba, Pickable;
        internal float Width;
    }

    /// <summary>Appends local geometry directly into the Scene view buffers. Valid only during the call.</summary>
    public readonly unsafe ref struct GizmoWriter
    {
        private readonly GizmoOutput* _out;
        private readonly ReadOnlySpan<byte> _flags;
        private readonly int _mask;
        internal GizmoWriter(GizmoOutput* output, GizmoInput* input, bool selectedOnly)
        {
            _out = output;
            _flags = new(input->Flags, input->Count);
            _mask = selectedOnly ? 3 : 1;
            _out->Row = -1;
        }

        /// <summary>Selects a row for subsequent drawing. Returns false and suppresses drawing for excluded rows.</summary>
        public bool Begin(int row)
        {
            bool visible = (_flags[row] & _mask) == _mask;
            _out->Row = visible ? row : -1;
            return visible;
        }

        /// <summary>Colour, with red in the low byte and alpha in the high byte.</summary>
        public uint Rgba { get => _out->Rgba; set => _out->Rgba = value; }
        /// <summary>Line width in points, initially one.</summary>
        public float Width { get => _out->Width; set => _out->Width = value; }
        /// <summary>Allow clicks to select the owner. Hidden and locked objects never answer.</summary>
        public bool Pickable { get => _out->Pickable != 0; set => _out->Pickable = value ? 1u : 0u; }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private void Add(uint kind, Vec3 a, Vec3 b = default, Vec3 c = default, uint first = 0, uint size = 0)
        {
            var w = _out;
            if (w->Row < 0) return;
            uint index = w->Count;
            if (index < w->Capacity)
                w->Data[index] = new GizmoPrimitive { A = a, Width = w->Width, B = b, Rgba = w->Rgba, C = c,
                    Row = w->Row, Kind = kind, Pickable = w->Pickable, First = first, Size = size };
            if (index != uint.MaxValue) w->Count = index + 1;
        }

        /// <summary>Draws a line between two points.</summary>
        public void Line(Vec3 a, Vec3 b) => Add(0, a, b);
        /// <summary>Draws a filled triangle.</summary>
        public void Triangle(Vec3 a, Vec3 b, Vec3 c) => Add(1, a, b, c);
        /// <summary>Places a badge at a local position.</summary>
        public void Icon(Vec3 at, GizmoIcon image) => Add(2, at, first: (uint)image);
        /// <summary>Copies text into the editor's UTF-8 buffer.</summary>
        public void Label(Vec3 at, ReadOnlySpan<char> text)
        {
            if (_out->Row < 0 || text.IsEmpty) return;
            uint first = _out->Used;
            Add(3, at, first: first, size: WriteText(text));
        }

        private uint WriteText(ReadOnlySpan<char> text)
        {
            int length = Encoding.UTF8.GetByteCount(text);
            uint first = _out->Used;
            _out->Used = checked(first + (uint)length);
            if (_out->Used <= _out->Bytes) Encoding.UTF8.GetBytes(text, new Span<byte>(_out->Text + first, length));
            return (uint)length;
        }

        private void Handle(uint kind, ReadOnlySpan<char> field, Vec3 position, Vec3 value, Vec3 axis)
        {
            if (_out->Row < 0 || (_flags[_out->Row] & 6) != 2) return;
            if (field.IsEmpty || (kind != 7 && !(axis.LengthSquared > 0)))
                throw new ArgumentException("Give a field path and a nonzero handle axis.");
            uint first = _out->Used;
            Add(kind, position, value, axis, first, WriteText(field));
        }

        /// <summary>Binds a Vec3 to a point moving in the view plane.</summary>
        public void Point(ReadOnlySpan<char> field, Vec3 value) => Handle(7, field, value, value, default);

        /// <summary>Binds a signed distance to one axis through the origin.</summary>
        public void Axis(ReadOnlySpan<char> field, Vec3 origin, Vec3 axis, float value)
        {
            axis = axis.Normalized;
            Handle(8, field, origin + axis * value, new(value, 0, 0), axis);
        }

        /// <summary>Binds a non-negative radius to a handle along the given direction.</summary>
        public void Radius(ReadOnlySpan<char> field, Vec3 center, Vec3 direction, float radius)
        {
            Vec3 axis = direction.Normalized;
            Handle(9, field, center + axis * radius, new(radius, 0, 0), axis);
        }

        /// <summary>Draws a wire box with six face controls bound to its Vec3 half extents.</summary>
        public void Box(ReadOnlySpan<char> field, Vec3 center, Vec3 half)
        {
            Box(center, half);
            for (int sign = -1; sign <= 1; sign += 2)
            {
                Handle(10, field, center + Vec3.Right * (sign * half.x), half, Vec3.Right * sign);
                Handle(10, field, center + Vec3.Up * (sign * half.y), half, Vec3.Up * sign);
                Handle(10, field, center + Vec3.Forward * (sign * half.z), half, Vec3.Forward * sign);
            }
        }

        /// <summary>Draws an axis-aligned box given its centre and half extents.</summary>
        [MethodImpl(MethodImplOptions.AggressiveOptimization)]
        public void Box(Vec3 center, Vec3 half, GizmoFill fill = GizmoFill.Wire)
        {
            Vec3 a = center - half, b = center + half;
            Vec3 p = new(b.x, a.y, a.z), q = new(b.x, b.y, a.z), r = new(a.x, b.y, a.z);
            Vec3 s = new(a.x, a.y, b.z), t = new(b.x, a.y, b.z), u = new(a.x, b.y, b.z);
            if (fill == GizmoFill.Wire)
            {
                Line(a,p); Line(s,t); Line(a,s);
                Line(p,q); Line(t,b); Line(p,t);
                Line(q,r); Line(b,u); Line(q,b);
                Line(r,a); Line(u,s); Line(r,u);
            }
            else Frustum(stackalloc Vec3[] { a,p,q,r,s,t,b,u }, fill);
        }

        private void Quad(Vec3 a, Vec3 b, Vec3 c, Vec3 d) { Triangle(a,b,c); Triangle(a,c,d); }

        /// <summary>Joins two rings of four corners in matching order.</summary>
        public void Frustum(scoped ReadOnlySpan<Vec3> corners, GizmoFill fill = GizmoFill.Wire)
        {
            if (corners.Length != 8) throw new ArgumentException("Give two rings of four corners.", nameof(corners));
            for (int i = 0; i < 4; ++i)
            {
                int j = (i + 1) % 4;
                if (fill == GizmoFill.Wire)
                {
                    Line(corners[i], corners[j]);
                    Line(corners[i+4], corners[j+4]);
                    Line(corners[i], corners[i+4]);
                }
                else Quad(corners[i], corners[j], corners[j+4], corners[i+4]);
            }
            if (fill == GizmoFill.Solid)
            {
                Quad(corners[3], corners[2], corners[1], corners[0]);
                Quad(corners[4], corners[5], corners[6], corners[7]);
            }
        }

        /// <summary>Draws indexed triangles. Returns false without drawing for incomplete or out-of-range indices.</summary>
        public bool Mesh(ReadOnlySpan<Vec3> vertices, ReadOnlySpan<int> indices, GizmoFill fill = GizmoFill.Wire)
        {
            if (indices.Length % 3 != 0) return false;
            foreach (int i in indices) if ((uint)i >= (uint)vertices.Length) return false;
            for (int i = 0; i < indices.Length; i += 3)
            {
                Vec3 a = vertices[indices[i]], b = vertices[indices[i+1]], c = vertices[indices[i+2]];
                if (fill == GizmoFill.Wire) { Line(a,b); Line(b,c); Line(c,a); }
                else Triangle(a,b,c);
            }
            return true;
        }

        private const int Sides = 32;
        private static Vec3 Around(Vec3 u, Vec3 v, float angle) => u * MathF.Cos(angle) + v * MathF.Sin(angle);

        /// <summary>Draws an arc or sector with two radius vectors. Start and sweep are radians.</summary>
        public void Arc(Vec3 center, Vec3 u, Vec3 v, float start, float sweep, GizmoFill fill = GizmoFill.Wire)
        {
            if (!float.IsFinite(sweep) || sweep == 0) return;
            int n = (int)Math.Clamp(MathF.Ceiling(MathF.Abs(sweep) * (Sides / MathF.Tau)), 1, 256);
            Vec3 p = center + Around(u, v, start);
            for (int i = 1; i <= n; ++i)
            {
                Vec3 q = center + Around(u, v, start + sweep * ((float)i / n));
                if (fill == GizmoFill.Wire) Line(p, q);
                else Triangle(center, p, q);
                p = q;
            }
        }

        /// <summary>Draws a sphere about the centre.</summary>
        public void Sphere(Vec3 center, float radius, GizmoFill fill = GizmoFill.Wire) => Capsule(center, center, radius, fill);
        /// <summary>Draws a capsule between the centres of the end caps.</summary>
        public void Capsule(Vec3 a, Vec3 b, float radius, GizmoFill fill = GizmoFill.Wire) => Lathe(a,b,radius,fill,Ends.Round);
        /// <summary>Draws a cylinder between the centres of the flat ends.</summary>
        public void Cylinder(Vec3 a, Vec3 b, float radius, GizmoFill fill = GizmoFill.Wire) => Lathe(a,b,radius,fill,Ends.Flat);
        /// <summary>Draws a cone from the centre of its base to its tip.</summary>
        public void Cone(Vec3 center, Vec3 tip, float radius, GizmoFill fill = GizmoFill.Wire) => Lathe(center,tip,radius,fill,Ends.Pointed);

        private enum Ends { Flat, Pointed, Round }
        private void Lathe(Vec3 a, Vec3 b, float r, GizmoFill fill, Ends ends)
        {
            if (!(r > 0)) return;
            Vec3 n = a == b ? Vec3.Up : (b - a).Normalized;
            Vec3 u = Vec3.Cross(n, MathF.Abs(n.x) < 0.9f ? Vec3.Right : Vec3.Forward).Normalized, v = Vec3.Cross(n, u);
            bool sphere = ends == Ends.Round && a == b;
            if (!sphere) Band(a,b,u,v,r,ends == Ends.Pointed ? 0 : r,fill);
            if (ends != Ends.Round)
            {
                if (fill == GizmoFill.Solid)
                {
                    Band(a,a,u,v,0,r,fill);
                    if (ends == Ends.Flat) Band(b,b,u,v,r,0,fill);
                }
                return;
            }
            if (fill == GizmoFill.Wire)
            {
                if (sphere) Arc(a, u*r, v*r, 0, MathF.Tau);
                Arc(a, u*r, n*r, MathF.PI, MathF.PI);
                Arc(b, u*r, n*r, 0, MathF.PI);
                Arc(a, v*r, n*r, MathF.PI, MathF.PI);
                Arc(b, v*r, n*r, 0, MathF.PI);
                return;
            }
            float height = 0, radius = r;
            for (int i = 1; i <= Sides/4; ++i)
            {
                float angle = MathF.Tau * i / Sides;
                float next = r * MathF.Sin(angle), rim = i == Sides/4 ? 0 : r * MathF.Cos(angle);
                Band(a-n*next, a-n*height, u,v,rim,radius,fill);
                Band(b+n*height, b+n*next, u,v,radius,rim,fill);
                height = next;
                radius = rim;
            }
        }

        private void Band(Vec3 a, Vec3 b, Vec3 u, Vec3 v, float r, float s, GizmoFill fill)
        {
            Vec3 p = u;
            for (int i = 1; i <= Sides; ++i)
            {
                Vec3 q = i == Sides ? u : Around(u, v, MathF.Tau * i / Sides);
                if (fill == GizmoFill.Wire)
                {
                    if (r > 0) Line(a+p*r, a+q*r);
                    if (s > 0) Line(b+p*s, b+q*s);
                    if (i % (Sides/4) == 0) Line(a+q*r, b+q*s);
                }
                else
                {
                    if (r > 0) Triangle(a+p*r, a+q*r, b+p*s);
                    if (s > 0) Triangle(b+q*s, b+p*s, a+q*r);
                }
                p = q;
            }
        }
    }
}
