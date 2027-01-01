// source: own, manual 60 "Railway commands and scripts"
using System;
using System.Globalization;
using System.Text.Json;
using System.Text.Json.Nodes;
using Jage.Native;

namespace Jage
{
    /// <summary>A world pose with the positive z axis along the line and positive x to the left.</summary>
    public readonly record struct RailFrame(Vec3d Centre, Vec3d Forward, Vec3d Left, Vec3d Up);
    /// <summary>Running contacts in metres, rotation in radians and joints since the previous sample.</summary>
    public readonly record struct RailAxle(RailFrame Frame, Vec3d Left, Vec3d Right, int Track, double Metre, double Rotation, ulong Joints);
    /// <summary>The pose of one car. Travel is in metres and speed in metres per second.</summary>
    public readonly record struct RailCar(double Travel, double Speed, RailFrame Body, RailFrame FrontBogie,
        RailFrame RearBogie, Vec3d Front, Vec3d Rear, RailAxle First, RailAxle Second, RailAxle Third, RailAxle Fourth);
    /// <summary>A departure in starting way order.</summary>
    public readonly record struct RailTrain(string Way, int Cars, double RouteLength, double Loop);

    /// <summary>Prepare a timetable on a merged network. Changes affect the next departure.</summary>
    public sealed class RailPlan
    {
        private readonly JsonObject file;
        public RailPlan(string network) => file = JsonNode.Parse(network)!.AsObject();
        public string Network => file.ToJsonString();

        private JsonObject? Settings(string way)
        {
            if (file["ways"] is not JsonArray ways) return null;
            foreach (var item in ways)
            {
                if (item is not JsonObject row || (string?)row["id"] != way) continue;
                row["rail"] ??= new JsonObject();
                return row["rail"] as JsonObject;
            }
            return null;
        }

        /// <summary>Set a train on its first track. Stops count tail travel in metres.</summary>
        public bool SetTrain(string way, int cars, double speedKmh, ReadOnlySpan<double> stops, double dwell = 15)
        {
            if (cars is < 1 or > 65536 || !(speedKmh >= 0 && speedKmh <= 1e8) || !(dwell >= 0 && dwell <= 86400)) return false;
            var list = new JsonArray();
            double previous = 0;
            foreach (double value in stops)
            {
                if (!(value > previous && value <= 1e8)) return false;
                JsonNode? stop = JsonValue.Create(value);
                list.Add(stop);
                previous = value;
            }
            if (Settings(way) is not { } settings) return false;
            settings["train"] = new JsonObject { ["cars"] = cars, ["speed"] = speedKmh, ["stops"] = list, ["dwell"] = dwell };
            return true;
        }

        /// <summary>Select a branch by its attached end. A crossover needs both ends set.</summary>
        public bool SetSwitch(string branch, bool from, bool divert)
        {
            if (Settings(branch) is not { } settings) return false;
            settings[from ? "divertFrom" : "divertTo"] = divert;
            return true;
        }

        /// <summary>Choose timber instead of cast concrete on a track.</summary>
        public bool SetWoodenSleepers(string way, bool wooden)
        {
            if (Settings(way) is not { } settings) return false;
            settings["wooden"] = wooden;
            return true;
        }

        public bool CloseCrossings(string way, bool closed)
        {
            if (Settings(way) is not { } settings) return false;
            settings["closed"] = closed;
            return true;
        }

        public Railway Dispatch(double ground = 0, params string[] kinds) => Railway.Build(Network, ground, kinds);
    }

    /// <summary>Routes reserved at departure. Build on a worker and dispose when the last train has cleared.</summary>
    public sealed class Railway : IDisposable
    {
        private ulong handle;
        private readonly RailTrain[] trains;
        public ReadOnlySpan<RailTrain> Trains => trains;
        public string Report { get; }
        private readonly bool complete;
        public bool Ok => Available && complete;
        /// <summary>Valid tracks can run even if Report lists errors on other tracks.</summary>
        public bool Available => handle != 0;

        private Railway(string report)
        {
            Report = report;
            using var doc = JsonDocument.Parse(report);
            var root = doc.RootElement;
            if (!root.TryGetProperty("handle", out var id)) { trains = []; return; }
            complete = root.GetProperty("ok").GetBoolean();
            handle = id.GetUInt64();
            var items = root.GetProperty("trains");
            trains = new RailTrain[items.GetArrayLength()];
            int i = 0;
            foreach (var item in items.EnumerateArray())
                trains[i++] = new RailTrain(item.GetProperty("way").GetString()!, item.GetProperty("cars").GetInt32(),
                    item.GetProperty("length").GetDouble(), item.GetProperty("loop").GetDouble());
        }

        /// <summary>Prepare all routes once, using the given ground for points without fixed heights.</summary>
        public static Railway Build(string network, double ground = 0, params string[] kinds)
        {
            var request = new JsonObject { ["op"] = "railway", ["network"] = network, ["ground"] = ground, ["keep"] = true };
            var list = new JsonArray();
            foreach (var kind in kinds)
            {
                JsonNode? text = JsonValue.Create(kind);
                list.Add(text);
            }
            request["kinds"] = list;
            return new Railway(Roads.Request(request.ToJsonString()));
        }

        /// <summary>The process-local departure number for roads.control in Play.</summary>
        public ulong Handle => handle;
        public string ControlReport { get; private set; } = "";

        private bool Control(string way, string field, bool on, double seconds)
        {
            if (!Available || !(seconds >= 0 && seconds <= 1e10)) return false;
            var query = new JsonObject { ["op"] = "rail-control", ["handle"] = handle, ["way"] = way,
                ["field"] = field, ["on"] = on, ["seconds"] = seconds };
            ControlReport = Roads.Request(query.ToJsonString());
            using var doc = JsonDocument.Parse(ControlReport);
            return doc.RootElement.GetProperty("ok").GetBoolean();
        }

        /// <summary>Throw an unreserved switch on this departure at the given simulation second.</summary>
        public bool SetSwitch(string branch, bool from, bool divert, double seconds) =>
            Control(branch, from ? "from" : "to", divert, seconds);

        /// <summary>Set all crossing gates on a track without replacing the departure.</summary>
        public bool CloseCrossings(string way, bool closed) => Control(way, "gates", closed, 0);

        public void Dispose()
        {
            if (handle == 0) return;
            Roads.Request(FormattableString.Invariant($"{{\"op\":\"rail-release\",\"handle\":{handle}}}"));
            handle = 0;
        }

        private ref struct Request(Span<byte> buffer)
        {
            private readonly Span<byte> data = buffer;
            private int count;

            public void Add<T>(T number) where T : struct, IUtf8SpanFormattable
            {
                data[count] = count == 0 ? (byte)'[' : (byte)',';
                ++count;
                number.TryFormat(data[count..], out int written, default, CultureInfo.InvariantCulture);
                count += written;
            }

            public uint Finish()
            {
                data[count] = (byte)']';
                return (uint)count + 1;
            }
        }

#if JAGE_ENGINE_SERVICES
        /// <summary>Whether the renderer has installed the requested cells in this world.</summary>
        public unsafe bool Ready(World world)
        {
            if (!Available || !Engine.Attached) return false;
            Span<byte> query = stackalloc byte[32];
            Span<byte> reply = stackalloc byte[8];
            var fields = new Request(query);
            fields.Add(handle);
            uint size = fields.Finish();
            fixed (byte* service = "rail-view"u8, input = query, output = reply)
                return Engine.Api->module_request(world.Checked, service, 9, input, size, output, 8) == 4 && reply[0] == 't';
        }

        /// <summary>Show the departure in the presented world and stream cells around the eye. Call every frame.</summary>
        public unsafe bool Show(World world, Vec3d eye, double seconds)
        {
            if (!Available || !Engine.Attached) return false;
            Span<byte> query = stackalloc byte[256];
            Span<byte> reply = stackalloc byte[8];
            var fields = new Request(query);
            fields.Add(handle);
            fields.Add(eye.x);
            fields.Add(eye.y);
            fields.Add(eye.z);
            fields.Add(seconds);
            uint size = fields.Finish();
            fixed (byte* service = "rail-view"u8, input = query, output = reply)
                return Engine.Api->module_request(world.Checked, service, 9, input, size, output, 8) == 4 && reply[0] == 't';
        }
#endif

        private ref struct Row
        {
            private Utf8JsonReader reader;
            public Row(ReadOnlySpan<byte> bytes) { reader = new Utf8JsonReader(bytes); reader.Read(); }
            private double Number() { reader.Read(); return reader.GetDouble(); }
            private ulong Count() { reader.Read(); return reader.GetUInt64(); }
            private Vec3d Point() => new(Number(), Number(), Number());
            private RailFrame Frame() => new(Point(), Point(), Point(), Point());
            private RailAxle Axle() => new(Frame(), Point(), Point(), (int)Count(), Number(), Number(), Count());
            public RailCar Car() => new(Number(), Number(), Frame(), Frame(), Frame(), Point(), Point(), Axle(), Axle(), Axle(), Axle());
        }

        /// <summary>Sample one zero-based car at two simulation times in seconds without allocating.</summary>
        public unsafe bool Sample(int train, int car, double seconds, double previous, out RailCar result)
        {
            result = default;
            if (!Available || !Engine.Attached || (uint)train >= (uint)trains.Length || (uint)car >= (uint)trains[train].Cars ||
                !(previous >= 0 && previous <= seconds && seconds <= 1e10)) return false;
            Span<byte> query = stackalloc byte[256];
            Span<byte> reply = stackalloc byte[4096];
            var fields = new Request(query);
            fields.Add(handle);
            fields.Add(train);
            fields.Add(car);
            fields.Add(seconds);
            fields.Add(previous);
            uint size = fields.Finish();
            uint n;
            fixed (byte* service = "roads"u8, input = query, output = reply)
                n = Engine.Api->module_request(null, service, 5, input, size, output, (uint)reply.Length);
            if (n <= 2 || n > reply.Length || reply[0] != '[') return false;
            result = new Row(reply[..(int)n]).Car();
            return true;
        }
    }
}
