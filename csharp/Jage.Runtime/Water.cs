// source: own, manual 37 "The sea at a point"
using System;
using System.Runtime.InteropServices;
using Jage.Native;

namespace Jage
{
    /// <summary>Shared bank rules, applied by the editor or by a running world. Chapter 37 describes the bands and hand edits.</summary>
    public static class WaterBanks
    {
        private static bool Valid(string name)
        {
            if (name.Length > 80) return false;
            foreach (char c in name)
                if (!char.IsAsciiLetterOrDigit(c) && c != '-' && c != '_') return false;
            return true;
        }

        /// <summary>Set a lake or river's bank in play. An empty name removes it. Placement runs off the frame thread.</summary>
        public static bool Apply(World world, Entity water, string rule, uint seed = 1)
        {
            if (!Engine.Attached || !Valid(rule) || !world.TryGet(water, out Components.Water body)) return false;
            body.bank_rule = rule.Length == 0 ? default : EngineMemory.Intern(rule);
            body.bank_seed = seed;
            world.Set(water, in body);
            return true;
        }

        internal static (string Id, string Rule, uint Seed)? Pending;
        internal static bool InEditor;

        /// <summary>Queue one water.bank edit for a successful editor [Tool]. The id is local to the open scene.</summary>
        public static bool Apply(string id, string rule, uint seed = 1)
        {
            if (!ToolRun.IsRunning || !InEditor || Pending.HasValue || !Valid(rule)) return false;
            Pending = (id, rule, seed);
            return true;
        }
    }

    /// <summary>Water from C# (chapter 37): the water surface over a point at a simulation step and the ocean's wave height. The answers come from the deterministic sampler buoyancy reads, so a script, the engine and every peer see the same bits. The class is WaterSampler because the Ocean and Water components already hold those names in Jage.Components.</summary>
    public static unsafe class WaterSampler
    {
        /// <summary>The surface over a point: its height, normal and the water's velocity there (waves or a river's flow), and the entity it belongs to.</summary>
        public readonly record struct Surface(float Height, Vec3 Normal, Vec3 Velocity, Entity Owner);

        /// <summary>The water over a world point at a simulation step of a base rate; false where there is none (no ocean, outside every lake and river, the sea kept out by a WaterExcluder).</summary>
        public static bool TrySample(World world, Vec3 point, ulong step, uint baseHz, out Surface surface)
        {
            surface = default;
            if (!Engine.Attached) return false;
            float* p = stackalloc float[3] { point.x, point.y, point.z };
            float* o = stackalloc float[7];
            ulong owner = 0;
            if (Engine.Api->water_sample(world.Checked, p, step, baseHz, o, &owner) == 0) return false;
            surface = new Surface(o[0], new Vec3(o[1], o[2], o[3]), new Vec3(o[4], o[5], o[6]), new Entity(owner));
            return true;
        }

        /// <summary>A current in world metres per second and its turbulence from zero to one.</summary>
        [StructLayout(LayoutKind.Sequential)]
        public readonly struct FlowCell
        {
            public readonly float Vx, Vz, Turbulence;
            public FlowCell(float vx, float vz, float turbulence = 0) => (Vx, Vz, Turbulence) = (vx, vz, turbulence);
        }

        /// <summary>Set or update the current over an XZ rectangle. Cells run along X from the row at minimum Z. The engine copies the cells and keeps the previous field if validation fails.</summary>
        public static bool SetFlowField(World world, Entity water, Vec2 min, Vec2 max, uint width, uint height, ReadOnlySpan<FlowCell> cells)
        {
            if (!Engine.Attached) return false;
            float* rect = stackalloc float[4] { min.x, min.y, max.x, max.y };
            fixed (FlowCell* data = cells)
                return Engine.Api->water_set_flow_field(world.Checked, water.Id, rect, width, height, (float*)data, (uint)cells.Length) != 0;
        }

        /// <summary>Write a version 3 .jageflow file from rows along X starting at minimum Z. White water is empty or one byte per cell, 0 to 255, independent of drops. Call outside the frame loop. Returns false on an invalid field or write failure.</summary>
        public static bool WriteFlowFile(string path, Vec2 min, Vec2 max, uint width, uint height, ReadOnlySpan<FlowCell> cells, ReadOnlySpan<byte> whiteWater = default)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(path)) return false;
            byte[] utf8 = System.Text.Encoding.UTF8.GetBytes(path);
            float* rect = stackalloc float[4] { min.x, min.y, max.x, max.y };
            fixed (byte* name = utf8)
            fixed (FlowCell* data = cells)
            fixed (byte* mask = whiteWater)
                return Engine.Api->water_write_flow_file(name, (uint)utf8.Length, rect, width, height, (float*)data, (uint)cells.Length, mask, (uint)whiteWater.Length) != 0;
        }

        /// <summary>Foot in world metres, width and height in metres, flow in cubic metres per second.</summary>
        [StructLayout(LayoutKind.Sequential)]
        public readonly struct FlowDrop
        {
            public readonly Vec3 Foot;
            public readonly float Width, Height, Flow;
            public FlowDrop(Vec3 foot, float width, float height, float flow) => (Foot, Width, Height, Flow) = (foot, width, height, flow);
        }

        /// <summary>Return the total drop count in the active field and fill the span in downstream order. An empty span only counts.</summary>
        public static int GetFlowDrops(World world, Entity water, Span<FlowDrop> drops = default)
        {
            if (!Engine.Attached) return 0;
            fixed (FlowDrop* data = drops)
                return (int)Engine.Api->water_flow_drops(world.Checked, water.Id, (float*)data, (uint)drops.Length);
        }

        /// <summary>Remove the runtime current. Returns false if the entity has no Water.</summary>
        public static bool ClearFlowField(World world, Entity water) =>
            Engine.Attached && Engine.Api->water_clear_flow_field(world.Checked, water.Id) != 0;

        /// <summary>The significant wave height in metres of the world's ocean at a step, the weather applied; 0 without an ocean.</summary>
        public static float WaveHeight(World world, ulong step, uint baseHz) => Engine.Attached ? Engine.Api->ocean_wave_height(world.Checked, step, baseHz) : 0;
    }

    /// <summary>The waterfalls of a river from C# (chapter 37, "Let a river fall over an edge"): where its spline drops steeply its water leaves the edge and falls. The drawn fall, the surface sampler and the engine's sound read the same answer.</summary>
    public static unsafe class WaterFalls
    {
        /// <summary>What a fall lands in.</summary>
        public enum Pool { None = 0, River = 1, Lake = 2, Sea = 3 }

        /// <summary>One fall in world metres and seconds: the middle of the water where it leaves the river and where it lands, the level way over the edge, its widths there, the speeds it leaves and arrives with, the water over each metre of the edge in square metres per second, and how much foam, spray, mist and wet rock its foot makes (0 none).</summary>
        public readonly record struct Fall(Vec3 Edge, Vec3 Landing, Vec3 Along, float Width, float WidthFoot, float Height, float Seconds, float Launch, float Impact, float Discharge,
                                           float Strands, float Foam, float Spray, float Mist, float Wet, Pool Pool, Entity PoolBody);

        /// <summary>The falls of a river from its start on, up to the span's length; returns how many the river has (0 without one).</summary>
        public static int Read(World world, Entity river, Span<Fall> falls)
        {
            if (!Engine.Attached) return 0;
            const int most = 64, floats = 21;
            int room = Math.Min(falls.Length, most);
            float* o = stackalloc float[most * floats];
            ulong* pools = stackalloc ulong[most];
            int count = (int)Engine.Api->water_falls(world.Checked, river.Id, o, pools, (uint)room);
            for (int k = 0; k < Math.Min(count, room); k++)
            {
                float* v = o + k * floats;
                falls[k] = new Fall(new Vec3(v[0], v[1], v[2]), new Vec3(v[3], v[4], v[5]), new Vec3(v[6], 0, v[7]), v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17], v[18], v[19], (Pool)(int)v[20], new Entity(pools[k]));
            }
            return count;
        }
    }

    /// <summary>Weather and sky from C# (chapter 38): the world's weather resolved at a step, the wind with its gusts and the sky's bodies, the same values the C++ API resolves from the step counter, so nothing is replicated. WeatherState and SkyState, because Weather and Sky are the components.</summary>
    public static unsafe class WeatherState
    {
        public readonly record struct Resolved(bool Present, float WindSpeed, float WindDirection, float Gustiness, float CloudCoverage, float CloudDensity, float Rain,
                                               float FogDensity, float Cirrus, float Lighting, float Blend, float FogLayerDensity, float FogLayerHeight, float FogLayerAlbedo,
                                               float CloudType = 0.62f);

        /// <summary>The weather at a step (a transition blended continuously, as resolve does in C++); Present is false when the world has no Weather. The fog layer's three values and the cloud type come from their own rows (weather_fog_layer, weather_cloud_type): weather_resolve keeps its ten floats.</summary>
        public static Resolved Resolve(World world, ulong step, uint baseHz)
        {
            if (!Engine.Attached) return default;
            float* o = stackalloc float[10];
            float* layer = stackalloc float[3];
            int present = Engine.Api->weather_resolve(world.Checked, step, baseHz, o);
            Engine.Api->weather_fog_layer(world.Checked, step, baseHz, null, layer);
            float type = 0.62f;
            Engine.Api->weather_cloud_type(world.Checked, step, baseHz, null, &type);
            return new Resolved(present != 0, o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[8], o[9], layer[0], layer[1], layer[2], type);
        }

        /// <summary>The weather at a world point at a step: the weather zones over the point blended in, as resolve(world, step, hz, position) in C++. Rain is what falls at the point: 0 between two showers of a broken sky (chapter 38, "Rain from the clouds").</summary>
        public static Resolved Resolve(World world, ulong step, uint baseHz, Vec3 position)
        {
            if (!Engine.Attached) return default;
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            float* o = stackalloc float[10];
            float* layer = stackalloc float[3];
            int present = Engine.Api->weather_resolve_at(world.Checked, step, baseHz, p, o);
            Engine.Api->weather_fog_layer(world.Checked, step, baseHz, p, layer);
            float type = 0.62f;
            Engine.Api->weather_cloud_type(world.Checked, step, baseHz, p, &type);
            return new Resolved(present != 0, o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[8], o[9], layer[0], layer[1], layer[2], type);
        }

        /// <summary>The heights of the clouds (chapter 38): Altitude is the set height in metres with the day's rise, counted from the ground of the place when AboveGround is true and from sea level when not. Terrain is how much the land shapes the clouds, Peaks how much of the mountains stands in cloud, Spread how far the bases of one sky lie apart. The Second values are the second layer's, SecondCoverage 0 without one.</summary>
        public readonly record struct CloudHeights(bool Present, float Altitude, bool AboveGround, float Thickness, float Spread, float Terrain, float Peaks, float DayRise,
                                                   float SecondCoverage, float SecondDensity, float SecondAltitude, float SecondThickness, float SecondType);

        /// <summary>The heights of the world's clouds at a step.</summary>
        public static CloudHeights ResolveClouds(World world, ulong step, uint baseHz) => ResolveClouds(world, step, baseHz, null);

        /// <summary>The heights of the clouds at a world point at a step, the weather zones over the point blended in.</summary>
        public static CloudHeights ResolveClouds(World world, ulong step, uint baseHz, Vec3 position)
        {
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            return ResolveClouds(world, step, baseHz, p);
        }

        static CloudHeights ResolveClouds(World world, ulong step, uint baseHz, float* point)
        {
            if (!Engine.Attached) return default;
            float* o = stackalloc float[13];
            new Span<float>(o, 13).Clear();
            int present = Engine.Api->weather_cloud_heights(world.Checked, step, baseHz, point, o);
            return new CloudHeights(present != 0, o[0], o[1] != 0, o[2], o[3], o[4], o[5], o[6], o[7], o[8], o[9], o[10], o[11]);
        }

        /// <summary>The clouds over a point: IsCloud is true under one. Base is its underside and Top the height it rises to there, in metres; beside a cloud they are the ones a cloud would have there. Coverage is the share of the sky the clouds cover at the point, Gap the metres to the nearest cloud's outline, Standing how far the cloud stands at a summit instead of drifting with the wind.</summary>
        public readonly record struct CloudOver(bool IsCloud, float Base, float Top, float Coverage, float Gap, float Standing);

        /// <summary>The clouds over a world point at a step, the same on every player's machine: a pilot asks it for the ceiling, a game for the shadow of a cloud or the fog at a summit.</summary>
        public static CloudOver CloudsOver(World world, ulong step, uint baseHz, Vec3 position)
        {
            if (!Engine.Attached) return default;
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            float* o = stackalloc float[5];
            new Span<float>(o, 5).Clear();
            int cloud = Engine.Api->weather_cloud_over(world.Checked, step, baseHz, p, o);
            return new CloudOver(cloud != 0, o[0], o[1], o[2], o[3], o[4]);
        }

        /// <summary>The land the clouds take their heights from: the highest ground in metres and where it is, the lowest ground, and the most relief between a valley and the summits round it.</summary>
        public readonly record struct CloudLand(double Highest, double HighestX, double HighestZ, double Lowest, double Relief);

        /// <summary>The world's land; false in a world without terrain.</summary>
        public static bool TryCloudLand(World world, out CloudLand land)
        {
            land = default;
            if (!Engine.Attached) return false;
            double* o = stackalloc double[5];
            if (Engine.Api->weather_cloud_land(world.Checked, o) == 0) return false;
            land = new CloudLand(o[0], o[1], o[2], o[3], o[4]);
            return true;
        }

        /// <summary>The wind at a place: its velocity in m/s, the gust's share of it from 0 to 1 (0.5 on average) and how open the ground lies (1 level, less in the lee of a hill, more on a ridge).</summary>
        public readonly record struct WindAt(bool Present, Vec3 Velocity, float Share, float Exposure);

        /// <summary>The wind at a world point at a step with the gust front over it, the weather zones over the point blended in: the same on every machine that has the same ground loaded.</summary>
        public static WindAt Wind(World world, ulong step, uint baseHz, Vec3 position)
        {
            if (!Engine.Attached) return default;
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            float* o = stackalloc float[5];
            int present = Engine.Api->weather_wind_at(world.Checked, step, baseHz, p, o);
            return new WindAt(present != 0, new Vec3(o[0], o[1], o[2]), o[3], o[4]);
        }

        /// <summary>The wind at large with its gusts at a step in m/s: one value for the world, for what stands at no place. A place has its own in the other overload.</summary>
        public static Vec3 Wind(World world, ulong step, uint baseHz)
        {
            if (!Engine.Attached) return default;
            float* o = stackalloc float[3];
            Engine.Api->weather_wind(world.Checked, step, baseHz, o);
            return new Vec3(o[0], o[1], o[2]);
        }

        /// <summary>The gust at a world point at a step, 0 to 1: the gustiness there times the share of the gust front over it, the weather zones over the point blended in; 0 in a world without weather.</summary>
        public static float Gust(World world, ulong step, uint baseHz, Vec3 position)
        {
            if (!Engine.Attached) return 0;
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            return Engine.Api->weather_gust_at(world.Checked, step, baseHz, p);
        }
    }

    public static unsafe class SkyState
    {
        /// <summary>The hour and the unit directions towards the sun and the moon (+y up).</summary>
        public readonly record struct Bodies(float Hours, Vec3 Sun, Vec3 Moon);

        /// <summary>The sun crosses the horizon twice, stays up all day or stays below all day.</summary>
        public enum SolarDay { Normal = 1, PolarDay = 2, PolarNight = 3 }

        /// <summary>Solar hours at the horizon and height at noon in degrees. Both hours are -1 on a polar day or night.</summary>
        public readonly record struct Daylight(float Sunrise, float Sunset, float NoonHeight, SolarDay State);

        /// <summary>The daylight of the world's chosen day. False without a Sky.</summary>
        public static bool TryDaylight(World world, out Daylight daylight)
        {
            daylight = default;
            if (!Engine.Attached) return false;
            float* o = stackalloc float[3];
            int state = Engine.Api->sky_daylight(world.Checked, o);
            if (state == 0) return false;
            daylight = new Daylight(o[0], o[1], o[2], (SolarDay)state);
            return true;
        }

        /// <summary>The sky at a step; false when the world has no Sky.</summary>
        public static bool TryAt(World world, ulong step, uint baseHz, out Bodies bodies)
        {
            bodies = default;
            if (!Engine.Attached) return false;
            float* o = stackalloc float[7];
            if (Engine.Api->sky_state(world.Checked, step, baseHz, o) == 0) return false;
            bodies = new Bodies(o[0], new Vec3(o[1], o[2], o[3]), new Vec3(o[4], o[5], o[6]));
            return true;
        }
    }
}
