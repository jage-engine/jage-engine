// source: own, manual 26 "Presented world"
using Jage.Native;

namespace Jage
{
    /// <summary>The world the player presents each frame (manual chapter 26, "Presented world").</summary>
    public static unsafe class Player
    {
        /// <summary>Sets the world the player presents each frame; default clears the override back to automatic selection.</summary>
        public static void Present(World world)
        {
            if (Engine.Attached) Engine.Api->player_present_world(world.Handle == null ? null : world.Checked);
        }

        /// <summary>The world the player currently presents (override, else connected client with active screen camera, else host world).</summary>
        public static World Presented => Engine.Attached ? new World(Engine.Api->player_presented_world()) : default;
    }
}
