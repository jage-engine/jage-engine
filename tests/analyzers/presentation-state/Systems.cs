using Jage;

namespace Sample
{
    public sealed class SimDefaultSystem : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("Sample.SimDefault");
        public void OnUpdate(ref SystemContext ctx) { _ = ctx.World.IsVisualReady(Entity.Null); }
    }

    public sealed class SimExplicitSystem : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("Sample.SimExplicit").Group(SystemGroup.Simulation);
        public void OnUpdate(ref SystemContext ctx) { _ = ctx.World.IsVisualReady(Entity.Null); }
    }

    public sealed class LateSimSystem : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("Sample.LateSim").Group(SystemGroup.LateSimulation);
        public void OnUpdate(ref SystemContext ctx) { _ = ctx.World.IsVisualReady(Entity.Null); }
    }

    public sealed class ChunkSimSystem : IChunkSystem
    {
        public void Declare(SystemBuilder b) => b.Name("Sample.ChunkSim");
        public void Execute(ref SystemContext ctx, in Chunk chunk) { _ = ctx.World.IsVisualReady(Entity.Null); }
    }

    public sealed class SimBoundSystem : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("Sample.SimBound");
        public void OnUpdate(ref SystemContext ctx) { _ = Assets.IsBound(default); }
    }

    public sealed class SimBindStateSystem : ISystem
    {
        internal static AssetBind? Handle;
        public void Declare(SystemBuilder b) => b.Name("Sample.SimBindState");
        public void OnUpdate(ref SystemContext ctx) { _ = Handle!.Pending; _ = Handle!.Failed; _ = Handle!.IsDone; }
    }

    // the drawing's state in a behaviour's FixedUpdate is refused; the stop count is gameplay state
    public sealed class ParticleBehaviour
    {
        internal World W;
        internal Entity E;
        public void FixedUpdate()
        {
            if (!Jage.Particles.Particles.IsAlive(W, E)) return;
            _ = Jage.Particles.Particles.IsFinished(W, E);
            _ = Jage.Particles.Particles.StopTicksRemaining(W, E);
        }
    }

    public sealed class PresentationOkSystem : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("Sample.PresentationOk").Group(SystemGroup.Presentation);
        public void OnUpdate(ref SystemContext ctx)
        {
            _ = ctx.World.IsVisualReady(Entity.Null);
            _ = Assets.IsBound(default);
            _ = SimBindStateSystem.Handle!.Pending + SimBindStateSystem.Handle!.Failed;
            _ = SimBindStateSystem.Handle!.IsDone;
        }
    }
}
