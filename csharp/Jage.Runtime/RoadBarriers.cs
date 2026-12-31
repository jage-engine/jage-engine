// source: own, manual 60 "Barrier meshes and collision"
using System;
using System.IO;
using System.Text;
using System.Text.Json;

namespace Jage
{
    /// <summary>The kind decides which tests a barrier stops.</summary>
    public enum RoadBarrierTest : byte { Figure = 1, Shot = 2, Sight = 4 }

    /// <summary>One movable leaf. Rotate its draw part about Pivot and the world's up axis.</summary>
    public readonly record struct RoadGate(string Owner, Vec3d Pivot, double Width);

    /// <summary>Collision and hinges from a road network, available on the server.</summary>
    public sealed class RoadBarriers
    {
        private readonly double[] spans;
        private readonly RoadGate[] gates;
        private const int Stride = 14;

        /// <summary>In draw part order, starting at part one.</summary>
        public ReadOnlySpan<RoadGate> Gates => gates;
        /// <summary>The check result, including item and field for every problem.</summary>
        public string Report { get; }
        /// <summary>True when the network built successfully.</summary>
        public bool Ok { get; }

        private RoadBarriers(string report)
        {
            Report = report;
            using var doc = JsonDocument.Parse(report);
            var root = doc.RootElement;
            Ok = root.GetProperty("ok").GetBoolean();
            if (!Ok) { spans = []; gates = []; return; }
            var parts = root.GetProperty("gates");
            gates = new RoadGate[parts.GetArrayLength()];
            int i = 0;
            foreach (var g in parts.EnumerateArray())
            {
                var p = g.GetProperty("pivot");
                gates[i++] = new RoadGate(g.GetProperty("owner").GetString()!,
                    new Vec3d(p[0].GetDouble(), p[1].GetDouble(), p[2].GetDouble()), g.GetProperty("width").GetDouble());
            }
            var rows = root.GetProperty("collision");
            spans = new double[rows.GetArrayLength() * Stride];
            i = 0;
            foreach (var row in rows.EnumerateArray())
                foreach (var value in row.EnumerateArray()) spans[i++] = value.GetDouble();
        }

        /// <summary>Build a merged network on level ground. Fixed way heights take precedence.</summary>
        public static RoadBarriers Build(string network, double ground = 0)
        {
            using var stream = new MemoryStream();
            using (var writer = new Utf8JsonWriter(stream))
            {
                writer.WriteStartObject();
                writer.WriteString("op", "barriers");
                writer.WriteString("network", network);
                writer.WriteNumber("ground", ground);
                writer.WriteEndObject();
            }
            return new RoadBarriers(Roads.Request(Encoding.UTF8.GetString(stream.GetBuffer(), 0, (int)stream.Length)));
        }

        private static Vec3d Local(Vec3d p, Vec3d pivot, double c, double s)
        {
            var d = p - pivot;
            return new Vec3d(pivot.x + d.x * c - d.z * s, p.y, pivot.z + d.z * c + d.x * s);
        }

        private static bool Clip(double a, double b, ref double lo, ref double hi)
        {
            if (a < 0 && b < 0) return false;
            if (a < 0) lo = System.Math.Max(lo, a / (a - b));
            if (b < 0) hi = System.Math.Min(hi, a / (a - b));
            return lo <= hi;
        }

        /// <summary>Test a segment without allocating. Gate angles are in radians, in Gates order. Missing angles are zero.</summary>
        public bool Blocks(Vec3d from, Vec3d to, RoadBarrierTest test, ReadOnlySpan<double> angles = default)
        {
            for (int i = 0; i < spans.Length; i += Stride)
            {
                if (((int)spans[i + 13] & (int)test) == 0) continue;
                int gate = (int)spans[i + 12] - 1;
                Vec3d a = from, b = to;
                if (gate >= 0 && gate < angles.Length)
                {
                    double c = DeterministicMath.Cos(angles[gate]), s = DeterministicMath.Sin(angles[gate]);
                    a = Local(a, gates[gate].Pivot, c, s);
                    b = Local(b, gates[gate].Pivot, c, s);
                }
                double lo = 0, hi = 1;
                bool Side(int j, int k)
                {
                    double x = spans[i + j], z = spans[i + j + 1];
                    double dx = spans[i + k] - x, dz = spans[i + k + 1] - z;
                    return Clip(dx * (a.z - z) - dz * (a.x - x), dx * (b.z - z) - dz * (b.x - x), ref lo, ref hi);
                }
                if (!Side(0, 6) || !Side(6, 8) || !Side(8, 2) || !Side(2, 0)) continue;
                double enter = lo, exit = hi;
                bool Plane(int j, int tip, int level, double sign)
                {
                    double x = spans[i + j], z = spans[i + j + 1];
                    double dx = spans[i + j + 2] - x, dz = spans[i + j + 3] - z;
                    double den = dx * (spans[i + tip + 1] - z) - dz * (spans[i + tip] - x);
                    double h = spans[i + j + level], other = spans[i + 6 - j + level];
                    double Gap(Vec3d p) => sign * (p.y - h - (other - h) * ((dx * (p.z - z) - dz * (p.x - x)) / den));
                    return den != 0 && Clip(Gap(a), Gap(b), ref lo, ref hi);
                }
                for (int pair = 0; pair < 4; ++pair)
                {
                    lo = enter;
                    hi = exit;
                    if (!((pair & 2) != 0 ? Side(0, 8) && Plane(0, 8, 5, -1) : Side(8, 0) && Plane(6, 0, 5, -1))) continue;
                    if ((pair & 1) != 0 ? Side(6, 2) && Plane(0, 6, 4, 1) : Side(2, 6) && Plane(6, 2, 4, 1)) return true;
                }
            }
            return false;
        }
    }
}
