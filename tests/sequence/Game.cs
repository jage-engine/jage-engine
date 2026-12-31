using Jage;
using Jage.Components;

[assembly: Game(typeof(SequenceFixture.Game))]

namespace SequenceFixture
{
    public sealed class Game : IGame
    {
        internal enum LaunchMode { Slow, Fast }

        public void Setup(GameSetup setup) { }

        [SequenceAction("fixture.launch")]
        internal static void Launch(SequenceActionContext context, SequenceBindingName target, LaunchMode mode, bool live, AssetRef asset, int count = 2)
        {
            var ship = context.Resolve(target);
            if (!ship.IsNull && mode == LaunchMode.Fast && live && asset.id == 255)
                context.World.Get<Transform>(ship).position.x += count;
        }

        [SequenceAction("fixture.thrust", Span = true)]
        internal static void Thrust(SequenceActionContext context, SequenceBindingName target, float speed)
        {
            var ship = context.Resolve(target);
            if (!ship.IsNull && context.Phase != SequencePhase.Exit)
                context.World.Get<Transform>(ship).position.y = context.LocalNanoseconds * 1e-9f * speed;
        }
    }
}
