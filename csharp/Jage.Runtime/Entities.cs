// source: own, manual 22 "C# surface"
using System;
using Jage.Components;
using Jage.Native;

namespace Jage
{
    /// <summary>Entity names: a name code set (the EntityName component), else the name the entity's scene document gave it.</summary>
    public static unsafe class Names
    {
        public static string Get(World world, Entity e)
        {
            if (!Engine.Attached || !world.Exists(e)) return "";
            byte* data = null;
            uint n = Engine.Api->entity_name_snapshot(world.Checked, e.Id, &data);
            return NativeText.Take(data, n);
        }

        public static void Set(World world, Entity e, string name) => world.Set(e, new EntityName { name = EngineMemory.Intern(name) });

        /// <summary>a child by name, or a path of names separated by '/' (Transform.Find): null when none matches</summary>
        public static Entity FindChild(World world, Entity e, string path)
        {
            Entity at = e;
            foreach (var part in path.Split('/', StringSplitOptions.RemoveEmptyEntries))
            {
                Entity next = Entity.Null;
                foreach (var child in world.GetChildren(at))
                    if (Get(world, child) == part) { next = child; break; }
                if (next.IsNull) return Entity.Null;
                at = next;
            }
            return at;
        }
    }

    public readonly partial struct World
    {
        /// <summary>an instance under a parent: its local Transform kept, or (worldPositionStays) its world pose kept</summary>
        public Entity Instantiate(Entity prefab, Entity parent, bool worldPositionStays = false)
        {
            var e = Instantiate(prefab);
            if (parent.IsNull) return e;
            if (!worldPositionStays) { SetParent(e, parent); return e; }
            var t = Has<Transform>(e) ? Read<Transform>(e) : new Transform { rotation = Quat.Identity, scale = new Vec3(1) };
            SetParent(e, parent);
            Transforms.SetWorldPose(this, e, t.position, t.rotation, t.scale);
            return e;
        }

        /// <summary>an instance at a world pose, under a parent when one is given</summary>
        public Entity Instantiate(Entity prefab, Vec3 position, Quat rotation, Entity parent = default)
        {
            var e = Instantiate(prefab);
            if (!parent.IsNull) SetParent(e, parent);
            var scale = Has<Transform>(e) ? Read<Transform>(e).scale : new Vec3(1);
            Transforms.SetWorldPose(this, e, position, rotation, scale);
            return e;
        }
    }

    /// <summary>World matrices of entities: the transform system's LocalToWorld, composed along Parent where it has not run yet.</summary>
    public static class Transforms
    {
        public static Mat4 LocalToWorld(World world, Entity e)
        {
            if (world.Has<LocalToWorld>(e)) return world.Read<LocalToWorld>(e).value;
            var local = world.Has<Transform>(e) ? Mat4.TRS(world.Read<Transform>(e).position, world.Read<Transform>(e).rotation, world.Read<Transform>(e).scale) : Mat4.Identity;
            var parent = world.GetParent(e);
            return parent.IsNull ? local : LocalToWorld(world, parent) * local;
        }

        public static Mat4 WorldToLocal(World world, Entity e) => LocalToWorld(world, e).Inverse;
        public static Quat WorldRotation(World world, Entity e)
        {
            var r = world.Has<Transform>(e) ? world.Read<Transform>(e).rotation : Quat.Identity;
            var parent = world.GetParent(e);
            return parent.IsNull ? r : WorldRotation(world, parent) * r;
        }

        /// <summary>sets an entity's local Transform so that it sits at a world pose under its parent</summary>
        public static void SetWorldPose(World world, Entity e, Vec3 position, Quat rotation, Vec3 scale)
        {
            if (!world.Has<Transform>(e)) world.Add<Transform>(e);
            ref var t = ref world.Get<Transform>(e);
            var parent = world.GetParent(e);
            if (parent.IsNull) { t.position = position; t.rotation = rotation; t.scale = scale; return; }
            var m = LocalToWorld(world, parent);
            var pr = WorldRotation(world, parent).Conjugate;
            var ps = m.LossyScale;
            t.position = pr * (position - m.Position) / ps;
            t.rotation = pr * rotation;
            t.scale = scale / ps;
        }
        public static Vec3 LossyScale(World world, Entity e) => LocalToWorld(world, e).LossyScale;
        [Obsolete("RenderPosition is the place relative to the drawn origin (a Vec3, what this name gave), GlobalPosition the exact place in the world (a Vec3d)", error: true)]
        public static Vec3 WorldPosition(World world, Entity e) => RenderPosition(world, e);
        /// <summary>The place relative to the drawn origin: what drawing, sound and scene queries use. An origin move changes it.</summary>
        public static Vec3 RenderPosition(World world, Entity e) => LocalToWorld(world, e).Position;
        /// <summary>The exact place in the world: what is kept, saved, sent or compared between client and server.</summary>
        public static Vec3d GlobalPosition(World world, Entity e) =>
            world.Has<WorldPosition>(e) ? world.Read<WorldPosition>(e).ecef : FloatingOrigins.ToWorld(world, RenderPosition(world, e));

        /// <summary>The world matrix from the Transforms up the parents, this frame's edits included.</summary>
        public static Mat4 Composed(World world, Entity e)
        {
            var m = world.Has<Transform>(e) ? Mat4.TRS(world.Read<Transform>(e).position, world.Read<Transform>(e).rotation, world.Read<Transform>(e).scale) : Mat4.Identity;
            for (var p = world.GetParent(e); !p.IsNull; p = world.GetParent(p))
                if (world.Has<Transform>(p)) m = Mat4.TRS(world.Read<Transform>(p).position, world.Read<Transform>(p).rotation, world.Read<Transform>(p).scale) * m;
            return m;
        }
    }
}
