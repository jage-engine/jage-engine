// Rows that come or go while a loop walks them (manual 22, "Changes inside a loop"): one call per kind of change, which writes the exception's
// text, "none" when the loop ended as written, and what the loop saw.
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
using Jage;
using Jage.Animation;
using Jage.Collections;
using Jage.Components;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private const int LoopRows = 400;  // three chunks of Transform and LocalToWorld

        private static void AddInLoop(World world, Query query)
        {
            foreach (var chunk in query.Chunks) world.Add<NetAlwaysRelevant>(chunk.Entities[0]);
        }

        // the first run changes rows of its own loop; `kept` leaves the exception to the runtime
        sealed class LoopSystem : ISystem
        {
            private readonly bool _kept;
            private Query _query;
            public int Runs;
            public string Text = "none";
            public LoopSystem(bool kept) { _kept = kept; }
            public void Declare(SystemBuilder b) => b.Name("services.loop_system").Order(10);
            public void OnCreate(World world) => _query = world.Query<Transform>();
            public void OnDestroy() => _query.Dispose();
            public void OnUpdate(ref SystemContext ctx)
            {
                if (++Runs != 1) return;
                if (_kept) { AddInLoop(ctx.World, _query); return; }
                try { AddInLoop(ctx.World, _query); }
                catch (InvalidOperationException e) { Text = e.Message; }
            }
        }

        sealed class LoopBeat : ISystem
        {
            public int Runs;
            public void Declare(SystemBuilder b) => b.Name("services.loop_beat").Order(20);
            public void OnUpdate(ref SystemContext ctx) => ++Runs;
        }

        sealed class LoopChunks : IChunkSystem
        {
            public volatile string Text = "none";
            public void Declare(SystemBuilder b) => b.Name("services.loop_chunks").Read<Transform>();
            public void Execute(ref SystemContext ctx, in Chunk chunk)
            {
                try { ctx.World.Add<NetAlwaysRelevant>(chunk.Entities[0]); }
                catch (InvalidOperationException e) { Text = e.Message; }
            }
        }

        struct LoopJob : IJobParallelFor
        {
            public World World;
            public static volatile string Text = "none";
            public void Execute(int index)
            {
                try { World.Create<Transform>(); }
                catch (InvalidOperationException e) { Text = e.Message; }
            }
        }

        sealed class LoopJobs : ISystem
        {
            public void Declare(SystemBuilder b) => b.Name("services.loop_jobs").Order(10);
            public void OnUpdate(ref SystemContext ctx)
            {
                var job = new LoopJob { World = ctx.World };
                Jobs.ParallelFor(ref job, 64, 1);
            }
        }

        [UnmanagedCallersOnly]
        public static int LoopChanges(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string kind = r.Args[0];
            var world = NetBootstrap.CreateClientWorld("loop-changes");
            for (int i = 0; i < LoopRows; ++i) world.Create<Transform>();
            var all = world.Query<Transform>();
            var bare = world.Query().With<Transform>().Without<NetAlwaysRelevant>().Build();
            int chunks = 0, rows = 0;
            Entity first = all.First();
            Action loop = kind switch
            {
                "add" => () => AddInLoop(world, all),
                "add_every" => () =>
                {
                    foreach (var chunk in bare.Chunks)
                    {
                        var entities = chunk.Entities.ToArray();
                        foreach (var e in entities) world.Add<NetAlwaysRelevant>(e);
                    }
                },
                "add_rows" => () => { foreach (var row in all.Rows<Transform>()) { ++rows; world.Add<NetAlwaysRelevant>(row.Entity); } },
                "set" => () => { foreach (var chunk in all.Chunks) world.Set(chunk.Entities[0], new NetInGame()); },
                "remove" => () => { foreach (var chunk in all.Chunks) world.Remove<LocalToWorld>(chunk.Entities[0]); },
                "destroy" => () => { foreach (var chunk in all.Chunks) world.Destroy(chunk.Entities[0]); },
                "destroy_all" => () => { foreach (var chunk in all.Chunks) for (int i = 0; i < chunk.Count; ++i) world.Destroy(chunk.Entities[0]); },
                "create" => () => { foreach (var chunk in all.Chunks) world.Create<Transform>(); },
                "instantiate" => () => { foreach (var chunk in all.Chunks) world.Instantiate(first); },
                "shared" => () => { foreach (var chunk in all.Chunks) world.SetShared(chunk.Entities[0], new SimulationLod { period = 3, phase = 1 }); },
                "animator" => () => { foreach (var chunk in all.Chunks) Animators.Of(world, chunk.Entities[0]).SetShapeWeight("Smile", 0.5f); },
                "nested" => () =>
                {
                    var tagged = world.Query<NetInGame>();
                    world.Create<NetInGame>();
                    foreach (var chunk in all.Chunks)
                    {
                        ++chunks;
                        foreach (var inner in tagged.Chunks) { ++rows; world.Destroy(chunk.Entities[0]); }
                        ++rows;
                    }
                },
                "leave" => () => { foreach (var chunk in all.Chunks) { ++chunks; world.Destroy(chunk.Entities[0]); break; } },
                "others" => () => { foreach (var chunk in all.Chunks) { ++chunks; rows += chunk.Count; world.Create<NetInGame>(); rows += 0 * chunk.Count; } },
                "commands" => () =>
                {
                    foreach (var chunk in all.Chunks) { ++chunks; foreach (var e in chunk.Entities) world.Commands.Destroy(e); }
                    world.Playback();
                },
                "collect" => () =>
                {
                    using var found = all.CollectEntities(Allocator.Temp);
                    foreach (var e in found.AsSpan()) { ++rows; world.Destroy(e); }
                },
                _ => () => { },
            };
            string text = "none";
            try { loop(); }
            catch (InvalidOperationException e) { text = e.Message; }

            if (kind is "system" or "system_stops" or "chunk_system" or "parallel")
            {
                var sim = WorldTime.Of(world);
                var beat = new LoopBeat();
                var system = new LoopSystem(kind == "system_stops");
                var chunked = new LoopChunks();
                SystemGroups.Add(world, beat);
                if (kind == "chunk_system") SystemGroups.Add(world, chunked);
                else if (kind == "parallel") SystemGroups.Add(world, new LoopJobs());
                else SystemGroups.Add(world, system);
                sim.Run(3);
                text = kind == "chunk_system" ? chunked.Text : kind == "parallel" ? LoopJob.Text : system.Text;
                r.Put("runs", system.Runs);
                r.Put("beat", beat.Runs);
            }
            r.Put("text", text);
            r.Put("chunks", chunks);
            r.Put("rows", rows);
            r.Put("left", all.EntityCount);
            all.Dispose();
            bare.Dispose();
            NetWorlds.Destroy(world);
        });

        // Nanoseconds of a loop's step over 200 chunks and over their rows, the best of 60 (printed, no bound).
        [UnmanagedCallersOnly]
        public static int LoopCost(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var world = World.CreateWorld();
            for (int i = 0; i < 26000; ++i) world.Create<Transform>();
            using var all = world.Query<Transform>();
            long chunks = 0, rows = 0;
            double chunkNs = double.MaxValue, rowNs = double.MaxValue;
            float sum = 0;
            for (int round = 0; round < 60; ++round)
            {
                chunks = rows = 0;
                long at = Stopwatch.GetTimestamp();
                foreach (var chunk in all.Chunks) { ++chunks; sum += chunk.Count; }
                chunkNs = Math.Min(chunkNs, Stopwatch.GetElapsedTime(at).TotalNanoseconds / chunks);
                at = Stopwatch.GetTimestamp();
                foreach (var row in all.Rows<Transform>()) { ++rows; sum += row.Item1.position.x; }
                rowNs = Math.Min(rowNs, Stopwatch.GetElapsedTime(at).TotalNanoseconds / rows);
            }
            r.Put("chunks", chunks);
            r.Put("chunk_ns", chunkNs.ToString("F1", System.Globalization.CultureInfo.InvariantCulture));
            r.Put("rows", rows);
            r.Put("row_ns", rowNs.ToString("F2", System.Globalization.CultureInfo.InvariantCulture));
            r.Put("sum", sum != 0);
        });
    }
}
