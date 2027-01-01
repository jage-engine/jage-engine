// source: own, manual 40 "C#"
using System;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;
using Jage.Components;
using Jage.Native;

namespace Jage
{
    /// <summary>Phone AR from C# (chapter 40): the world's session is driven by its ArSession entity; these calls read its frame, cast hits, anchor entities and hand the camera image to detectors. Poses are in the AR world: right-handed, +y up, metres; screen points are pixels of the view with the origin top-left. Every call answers nothing while the world has no open session.</summary>
    public static unsafe class Ar
    {
        public readonly record struct Pose(Vec3 Position, Quat Rotation);

        /// <summary>Pixels of the unrotated CPU image, origin top-left.</summary>
        public readonly record struct Intrinsics(float Fx, float Fy, float Cx, float Cy, uint Width, uint Height);

        /// <summary>The camera image behind the view: its size, the device buffer's number and format (0 for a recorded image) and the texture coordinates (origin the image's first row) of the view's top-left, top-right, bottom-left and bottom-right corners.</summary>
        public readonly record struct Background(bool Valid, uint Width, uint Height, ulong Buffer, uint Format, Vec2 TopLeft, Vec2 TopRight, Vec2 BottomLeft, Vec2 BottomRight);

        public readonly record struct Frame(ulong Index, long TimestampNs, Pose Camera, Vec4 Lens, Intrinsics Intrinsics, bool LightValid, float LightIntensity,
                                            Vec3 ColorCorrection, ArThermalStatus Thermal, float ThermalHeadroom, ArTrackingState Tracking, ArTrackingFailure Failure,
                                            uint ViewWidth, uint ViewHeight, ArSessionState State, bool NewImage, Background Background);

        public enum HitKind : byte { Plane = 0, Point = 1 }

        /// <summary>+y the surface normal, +x across the ray, +z back towards the camera.</summary>
        public readonly record struct Hit(HitKind Kind, ulong Trackable, Pose Pose, float Distance);

        public enum PlaneType : byte { HorizontalUp = 0, HorizontalDown = 1, Vertical = 2 }

        public readonly record struct Plane(ulong Id, PlaneType Type, ArTrackingState Tracking, ulong SubsumedBy, Pose Center, float ExtentX, float ExtentZ, int PolygonVertices);

        public readonly record struct FeaturePoint(uint Id, Vec3 Position, float Confidence);

        public readonly record struct CameraConfig(uint ImageWidth, uint ImageHeight, uint TextureWidth, uint TextureHeight, uint MinFps, uint MaxFps, ArFacing Facing, bool Stabilization);

        public readonly record struct CameraExposure(bool CapSupported, long RequestedMaxNs, long AppliedMaxNs, long MinNs, long MaxNs, long LastExposureNs, float Iso, float MaxIso, float ExposureOffset);

        /// <summary>A marker the world's tracker delivered (an ArMarkerTracker entity): corners in image pixels, bottom-left, bottom-right, top-right, top-left of the black square; Region: found in a region around a marker tracked before, else in a whole-image scan.</summary>
        public readonly record struct Observation(uint Id, uint Hamming, float Margin, long FrameTimestampNs, ulong Frame, bool Region, Vec2 BottomLeft, Vec2 BottomRight, Vec2 TopRight, Vec2 TopLeft);

        /// <summary>The frame the session shows; false without a session.</summary>
        public static bool TryFrame(World world, out Frame frame)
        {
            frame = default;
            if (!Engine.Attached) return false;
            long* stamps = stackalloc long[4];
            float* o = stackalloc float[41];
            if (Engine.Api->ar_frame(world.Checked, stamps, o) == 0) return false;
            var background = new Background(o[30] != 0, (uint)o[31], (uint)o[32], (ulong)stamps[2], (uint)stamps[3], new Vec2(o[33], o[34]), new Vec2(o[35], o[36]),
                                            new Vec2(o[37], o[38]), new Vec2(o[39], o[40]));
            frame = new Frame((ulong)stamps[0], stamps[1], ReadPose(o), new Vec4(o[7], o[8], o[9], o[10]),
                              new Intrinsics(o[11], o[12], o[13], o[14], (uint)o[15], (uint)o[16]), o[17] != 0, o[18], new Vec3(o[19], o[20], o[21]),
                              (ArThermalStatus)(byte)o[22], o[23], (ArTrackingState)(byte)o[24], (ArTrackingFailure)(byte)o[25], (uint)o[26], (uint)o[27],
                              (ArSessionState)(byte)o[28], o[29] != 0, background);
            return true;
        }

        /// <summary>The frame's projection, column-major with clip depth 0 at near and 1 at far. Returns false without a session.</summary>
        public static bool TryProjection(World world, float nearPlane, float farPlane, out Mat4 projection)
        {
            projection = default;
            if (!Engine.Attached) return false;
            Mat4 m;
            if (Engine.Api->ar_projection(world.Checked, nearPlane, farPlane, (float*)&m) == 0) return false;
            projection = m;
            return true;
        }

        /// <summary>The hits at a screen point, nearest first; empty while the camera does not track.</summary>
        public static Hit[] HitTest(World world, Vec2 screen)
        {
            if (!Engine.Attached) return Array.Empty<Hit>();
            const int Room = 16;
            float* o = stackalloc float[Room * 8];
            ulong* ids = stackalloc ulong[Room * 2];
            uint count = Engine.Api->ar_hit_test(world.Checked, screen.x, screen.y, o, ids, Room);
            var hits = new Hit[Math.Min(count, (uint)Room)];
            for (int i = 0; i < hits.Length; i++) hits[i] = new Hit((HitKind)ids[i * 2], ids[i * 2 + 1], ReadPose(o + i * 8), o[i * 8 + 7]);
            return hits;
        }

        /// <summary>Anchors an entity at a pose (riding on the plane trackable when not 0): ArAnchor and its Transform; the anchor id, 0 when refused.</summary>
        public static ulong Anchor(World world, Entity entity, Pose pose, ulong trackable = 0)
        {
            if (!Engine.Attached) return 0;
            float* p = stackalloc float[7];
            WritePose(pose, p);
            return Engine.Api->ar_anchor_entity(world.Checked, entity.Id, p, trackable);
        }

        /// <summary>Anchors an entity where a hit landed, riding on its plane.</summary>
        public static ulong Anchor(World world, Entity entity, in Hit hit) => Anchor(world, entity, hit.Pose, hit.Kind == HitKind.Plane ? hit.Trackable : 0);

        public static bool ReleaseAnchor(World world, Entity entity) => Engine.Attached && Engine.Api->ar_anchor_release(world.Checked, entity.Id) != 0;

        public static Plane[] Planes(World world)
        {
            if (!Engine.Attached) return Array.Empty<Plane>();
            uint count = Engine.Api->ar_planes(world.Checked, null, null, 0);
            if (count == 0) return Array.Empty<Plane>();
            var raw = new float[checked((int)count * 12)];
            var ids = new ulong[checked((int)count * 2)];
            fixed (float* o = raw)
            fixed (ulong* d = ids)
            {
                count = Math.Min(count, Engine.Api->ar_planes(world.Checked, o, d, count));
                var planes = new Plane[count];
                for (int i = 0; i < planes.Length; i++)
                {
                    float* f = o + i * 12;
                    planes[i] = new Plane(d[i * 2], (PlaneType)(byte)f[0], (ArTrackingState)(byte)f[1], d[i * 2 + 1], ReadPose(f + 2), f[9], f[10], (int)f[11]);
                }
                return planes;
            }
        }

        /// <summary>A plane's polygon, x and z in its centre's space.</summary>
        public static Vec2[] PlanePolygon(World world, ulong plane)
        {
            if (!Engine.Attached) return Array.Empty<Vec2>();
            uint count = Engine.Api->ar_plane_polygon(world.Checked, plane, null, 0);
            var raw = new float[checked((int)count * 2)];
            fixed (float* o = raw) count = Math.Min(count, Engine.Api->ar_plane_polygon(world.Checked, plane, o, count));
            var polygon = new Vec2[count];
            for (int i = 0; i < polygon.Length; i++) polygon[i] = new Vec2(raw[i * 2], raw[i * 2 + 1]);
            return polygon;
        }

        public static FeaturePoint[] Points(World world)
        {
            if (!Engine.Attached) return Array.Empty<FeaturePoint>();
            uint count = Engine.Api->ar_points(world.Checked, null, null, 0);
            var raw = new float[checked((int)count * 4)];
            var ids = new uint[count];
            fixed (float* o = raw)
            fixed (uint* d = ids) count = Math.Min(count, Engine.Api->ar_points(world.Checked, o, d, count));
            var points = new FeaturePoint[count];
            for (int i = 0; i < points.Length; i++) points[i] = new FeaturePoint(ids[i], new Vec3(raw[i * 4], raw[i * 4 + 1], raw[i * 4 + 2]), raw[i * 4 + 3]);
            return points;
        }

        /// <summary>The frame's luminance plane (rows packed) into a buffer the caller keeps across frames, from any thread; false when the frame has none.</summary>
        public static bool TryCameraImage(World world, ref byte[] luminance, out uint width, out uint height)
        {
            width = height = 0;
            if (!Engine.Attached) return false;
            uint* size = stackalloc uint[2];
            uint bytes = Engine.Api->ar_camera_image(world.Checked, null, 0, size);
            if (bytes == 0) return false;
            if (luminance == null || luminance.Length < bytes) luminance = new byte[bytes];
            fixed (byte* o = luminance) bytes = Engine.Api->ar_camera_image(world.Checked, o, (uint)luminance.Length, size);
            width = size[0];
            height = size[1];
            return bytes != 0 && bytes <= luminance.Length;
        }

        public static CameraConfig[] CameraConfigs(World world)
        {
            if (!Engine.Attached) return Array.Empty<CameraConfig>();
            uint count = Engine.Api->ar_camera_configs_stabilization(world.Checked, null, 0);
            var raw = new uint[checked((int)count * 8)];
            fixed (uint* o = raw) count = Math.Min(count, Engine.Api->ar_camera_configs_stabilization(world.Checked, o, count));
            var configs = new CameraConfig[count];
            for (int i = 0; i < configs.Length; i++)
                configs[i] = new CameraConfig(raw[i * 8], raw[i * 8 + 1], raw[i * 8 + 2], raw[i * 8 + 3], raw[i * 8 + 4], raw[i * 8 + 5], (ArFacing)(byte)raw[i * 8 + 6], raw[i * 8 + 7] != 0);
            return configs;
        }

        /// <summary>Caps camera shutter duration in ms (0 resets to uncapped auto-exposure); false when unsupported or without a session.</summary>
        public static bool SetMaxExposureMs(World world, float maxExposureMs) =>
            Engine.Attached && Engine.Api->ar_set_max_exposure_ms(world.Checked, maxExposureMs) != 0;

        /// <summary>Reads exposure-cap state and live auto-exposure telemetry; false without an open session.</summary>
        public static bool TryCameraExposure(World world, out CameraExposure exposure)
        {
            exposure = default;
            if (!Engine.Attached) return false;
            long* ns = stackalloc long[5];
            float* o = stackalloc float[4];
            if (Engine.Api->ar_camera_exposure(world.Checked, ns, o) == 0) return false;
            exposure = new CameraExposure(o[0] != 0, ns[0], ns[1], ns[2], ns[3], ns[4], o[1], o[2], o[3]);
            return true;
        }

        /// <summary>Streams the session into a recording file from now on (images: with the camera's luminance planes); StopCapture ends the file.</summary>
        public static bool StartCapture(World world, string path, bool images = true) => StartCapture(world, path, images ? ArCaptureImages.Full : ArCaptureImages.None);

        /// <summary>The image mode of the ride recording: none, the luminance plane, or its half size; every: only every k-th frame's image.</summary>
        public static bool StartCapture(World world, string path, ArCaptureImages images, uint every = 1)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(path) || every == 0 || every > 0xFFFFFF) return false;
            byte[] utf8 = System.Text.Encoding.UTF8.GetBytes(path);
            fixed (byte* p = utf8) return Engine.Api->ar_capture(world.Checked, p, (uint)utf8.Length, (uint)images | (every << 8)) != 0;
        }

        /// <summary>A mapping pass (manual 40, "Mapping"): frames and marker detections only, what jage ar map build reads; StopCapture ends it.</summary>
        public static bool StartMappingCapture(World world, string path)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(path)) return false;
            byte[] utf8 = System.Text.Encoding.UTF8.GetBytes(path);
            fixed (byte* p = utf8) return Engine.Api->ar_capture(world.Checked, p, (uint)utf8.Length, 4u | (1u << 8)) != 0;
        }

        public static bool StopCapture(World world) => Engine.Attached && Engine.Api->ar_capture(world.Checked, null, 0, 0) != 0;

        /// <summary>The markers the tracker delivered at the last step (manual 40, "Marker detection"); empty without a running tracker.</summary>
        public static Observation[] Observations(World world)
        {
            if (!Engine.Attached) return Array.Empty<Observation>();
            uint count = Engine.Api->ar_observations(world.Checked, null, null, 0);
            if (count == 0) return Array.Empty<Observation>();
            var raw = new float[checked((int)count * 10)];
            var stamps = new long[checked((int)count * 3)];
            fixed (float* o = raw)
            fixed (long* t = stamps) count = Math.Min(count, Engine.Api->ar_observations(world.Checked, o, t, count));
            var all = new Observation[count];
            for (int i = 0; i < all.Length; i++)
            {
                int f = i * 10, k = i * 3;
                all[i] = new Observation((uint)(stamps[k + 2] & 0xFFFFFFFF), (uint)raw[f + 9], raw[f + 8], stamps[k], (ulong)stamps[k + 1], (stamps[k + 2] >> 32) != 0,
                                         new Vec2(raw[f], raw[f + 1]), new Vec2(raw[f + 2], raw[f + 3]), new Vec2(raw[f + 4], raw[f + 5]), new Vec2(raw[f + 6], raw[f + 7]));
            }
            return all;
        }

        /// <summary>Track and stations (manual 40): the progress along the ArRoute's track and the events of its RouteStation entities.</summary>
        public enum StationEventKind : byte { Entered = 0, Left = 1, Skipped = 2 }

        /// <summary>Late: the station's start passed while the route was hidden and it fired on recovery (Entered) or was passed beyond its window (Skipped).</summary>
        public readonly record struct StationEvent(Entity Station, StationEventKind Kind, bool Late, uint Lap, double Progress, long TimestampNs);

        public readonly record struct TrackProgress(double Progress, double Length, double Offset, uint Lap, bool OnTrack);

        /// <summary>The progress at the last step; false while the route has no track.</summary>
        public static bool TryTrackProgress(World world, out TrackProgress progress)
        {
            progress = default;
            if (!Engine.Attached) return false;
            double* o = stackalloc double[5];
            if (Engine.Api->ar_route_progress(world.Checked, o) == 0) return false;
            progress = new TrackProgress(o[0], o[1], o[2], (uint)o[3], o[4] != 0);
            return true;
        }

        /// <summary>The poll form: the station events since the last take, oldest first (the world keeps 1024 at most). InstallStations takes them each step instead.</summary>
        public static StationEvent[] TakeStationEvents(World world)
        {
            if (!Engine.Attached) return Array.Empty<StationEvent>();
            var all = new System.Collections.Generic.List<StationEvent>();
            ReadStationEvents(world, all);
            return all.Count == 0 ? Array.Empty<StationEvent>() : all.ToArray();
        }

        // the pump's events of one take, kept from step to step: a step without events allocates nothing
        private static readonly System.Collections.Generic.List<StationEvent> Pumped = new();
        private static bool _pumping;

        private static void ReadStationEvents(World world, System.Collections.Generic.List<StationEvent> all)
        {
            double* p = stackalloc double[16];
            ulong* w = stackalloc ulong[48];
            uint n;
            do
            {
                n = Engine.Api->ar_route_events(world.Checked, p, w, 16);
                for (uint i = 0; i < n; ++i)
                {
                    ulong k = w[i * 3 + 1];
                    all.Add(new StationEvent(new Entity(w[i * 3]), (StationEventKind)(k & 0xFF), (k & 256) != 0, (uint)(k >> 32), p[i], (long)w[i * 3 + 2]));
                }
            } while (n == 16);
        }

        [CalledPerEvent] public static event Action<StationEvent>? StationEntered;
        [CalledPerEvent] public static event Action<StationEvent>? StationLeft;
        [CalledPerEvent] public static event Action<StationEvent>? StationSkipped;

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            StationEntered = GameHandlers.Drop(StationEntered, owner);
            StationLeft = GameHandlers.Drop(StationLeft, owner);
            StationSkipped = GameHandlers.Drop(StationSkipped, owner);
        }

        /// <summary>Raises StationEntered, StationLeft and StationSkipped for the events taken now, in order. A subscriber that throws is stopped (removed from all three, its exception logged as a script fault); the other subscribers and the later events still arrive.</summary>
        public static void PumpStations(World world)
        {
            if (!Engine.Attached) return;
            // a handler that pumps again inside its event takes a list of its own
#pragma warning disable JAGE0018  // only for a handler that pumps again inside its event
            var events = _pumping ? new System.Collections.Generic.List<StationEvent>() : Pumped;
#pragma warning restore JAGE0018
            events.Clear();
            ReadStationEvents(world, events);
            if (events.Count == 0) return;
            bool outer = !_pumping;
            _pumping = true;
            try
            {
                foreach (var e in events) Raise(e);
            }
            finally
            {
                if (outer) _pumping = false;
            }
        }

        [PerEvent("A station was entered, left or skipped")]
        private static void Raise(StationEvent e)
        {
            var handlers = e.Kind == StationEventKind.Entered ? StationEntered : e.Kind == StationEventKind.Left ? StationLeft : StationSkipped;
            if (handlers == null) return;
            foreach (var d in handlers.GetInvocationList())
            {
                var handler = (Action<StationEvent>)d;
                try
                {
                    using var _ = GameHandlers.Scope(handler);
                    handler(e);
                }
                catch (Exception x)
                {
                    StationEntered -= handler;
                    StationLeft -= handler;
                    StationSkipped -= handler;
                    var who = RuntimeFeature.IsDynamicCodeSupported ? $"{handler.Method.DeclaringType?.FullName}.{handler.Method.Name}" : "a station handler";
                    Log.Error("script", $"{who} threw on a station event and is stopped: {x}");
                }
            }
        }

        private static readonly System.Runtime.CompilerServices.ConditionalWeakTable<GameSetup, object> StationsInstalled = new();

        /// <summary>A system right after ar.route that pumps the station events each step.</summary>
        public static void InstallStations(GameSetup game)
        {
            if (StationsInstalled.TryGetValue(game, out _)) return;
            StationsInstalled.Add(game, new object());
            game.Add(new StationPump());
        }

        private sealed class StationPump : ISystem
        {
            public void Declare(SystemBuilder b) => b.Name("Jage.Ar.Stations").Group(SystemGroup.Simulation).Order(-981);
            public void OnUpdate(ref SystemContext ctx) => PumpStations(ctx.World);
        }

        private static Pose ReadPose(float* f) => new(new Vec3(f[0], f[1], f[2]), new Quat(f[3], f[4], f[5], f[6]));

        private static void WritePose(in Pose pose, float* p)
        {
            p[0] = pose.Position.x; p[1] = pose.Position.y; p[2] = pose.Position.z;
            p[3] = pose.Rotation.x; p[4] = pose.Rotation.y; p[5] = pose.Rotation.z; p[6] = pose.Rotation.w;
        }
    }
}
