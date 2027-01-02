// source: own, manual 13 "World panels"
using Jage.Native;

namespace Jage.UI
{
    public struct WorldPanelHit
    {
        public Entity Entity;
        public float Distance, X, Y;
        public Vec3 Point;
        public bool Blocked;
    }

    /// <summary>Documents and pointer rays on the surfaces of the presented world.</summary>
    public static unsafe class WorldPanels
    {
        public static Document Document(World world, Entity entity) => EntityDocuments.Add(world, entity);

        /// <summary>A blocked surface gives false with its hit and Blocked set. Zero reach is unlimited.</summary>
        public static bool Raycast(World world, in Ray ray, float maxDistance, out WorldPanelHit hit)
        {
            Ray value = ray;
            float* v = stackalloc float[7];
            ulong entity = Engine.Api->ui_panel_raycast(world.Checked, &value.origin.x, maxDistance, v);
            hit = entity == 0 ? default : new WorldPanelHit {
                Entity = new Entity(entity), Distance = v[0], X = v[1], Y = v[2],
                Point = new Vec3(v[3], v[4], v[5]), Blocked = v[6] != 0
            };
            return entity != 0 && !hit.Blocked;
        }

        /// <summary>Use one id from 16 to 31 per hand or controller. The wheel is in notches.</summary>
        public static bool Pointer(World world, in Ray ray, PointerKind kind, int pointerId, float wheel = 0)
        {
            Ray value = ray;
            return Engine.Api->ui_panel_pointer(world.Checked, &value.origin.x, (uint)kind, (uint)pointerId, wheel) != 0;
        }

        public static void Focus(World world, Entity entity) => Engine.Api->ui_panel_focus(world.Checked, entity.Id);
    }
}
