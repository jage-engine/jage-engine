// source: own, manual 13 "World labels"
// Screen labels in the presented world (manual 13).
using System;
using Jage.Native;

namespace Jage.UI
{
    public struct WorldLabelState
    {
        public float X, Y, Opacity, Distance, EdgeAngle;
        public byte Slot;
        public bool Shown, Clamped, Occluded, Blocked;
    }

    public readonly struct LabelHandle
    {
        internal readonly World Owner;
        internal readonly ulong Id;
        internal LabelHandle(World world, ulong id) { Owner = world; Id = id; }
        public bool IsValid => WorldLabels.TryGetState(this, out _);
    }

    public struct LabelSettings
    {
        public Vec3 Offset, Extent;
        public Components.LabelSide Side;
        public float Gap = 6, Margin = 4;
        public byte Priority = 128, Moves;
        public bool Leader;
        public Components.LabelOcclusion Occlusion;
        public float OccludedOpacity;
        public ushort OcclusionLayers = 0xffff;
        public float FadeDistance, MaxDistance;
        public Components.LabelEdge Edge;
        public uint Layers = 1;

        public LabelSettings() { }

        internal readonly Components.WorldLabel Component => new()
        {
            offset = Offset, extent = Extent, side = Side, gap = Gap, margin = Margin, priority = Priority,
            moves = Moves, leader = Leader, occlusion = Occlusion, occluded_opacity = OccludedOpacity,
            occlusion_layers = OcclusionLayers, fade_distance = FadeDistance, max_distance = MaxDistance,
            edge = Edge, layers = Layers, enabled = true
        };
    }

    public static unsafe class WorldLabels
    {
        public static Document Document(World world)
        {
            var d = Jage.UI.Document.OfScene(Engine.Api->ui_label_document(world.Checked), default)!;
            d.LabelWorld = world;
            return d;
        }

        public static Element? Element(World world, Entity entity) => Ui.Wrap(Engine.Api->ui_label_element(world.Checked, entity.Id));

        public static void SetText(World world, Entity entity, ReadOnlySpan<char> text)
        {
            using var value = new Utf8(text, stackalloc byte[512]);
            Engine.Api->ui_label_text(world.Checked, entity.Id, value.Ptr, value.Length);
        }

        private static bool Read(World world, ulong entity, ulong id, out WorldLabelState state)
        {
            state = default;
            if (!world.IsValid || (entity == 0 && id == 0)) return false;
            float* values = stackalloc float[5];
            uint flags = 0;
            if (Engine.Api->ui_label_state(world.Checked, entity, id, values, &flags) == 0) return false;
            state = new WorldLabelState {
                X = values[0], Y = values[1], Opacity = values[2], Distance = values[3], EdgeAngle = values[4],
                Slot = (byte)(flags & 255), Shown = (flags & 256) != 0, Clamped = (flags & 512) != 0,
                Occluded = (flags & 1024) != 0, Blocked = (flags & 2048) != 0
            };
            return true;
        }

        public static bool TryGetState(World world, Entity entity, out WorldLabelState state) => Read(world, entity.Id, 0, out state);
        public static bool TryGetState(LabelHandle handle, out WorldLabelState state) => Read(handle.Owner, 0, handle.Id, out state);

        public static LabelHandle Attach(World world, Element element, Entity entity, in LabelSettings settings)
        {
            var value = settings.Component;
            return new(world, Engine.Api->ui_label_attach(world.Checked, element.Handle, entity.Id, null, &value, (uint)sizeof(Components.WorldLabel)));
        }

        public static LabelHandle Attach(World world, Element element, Vec3d position, in LabelSettings settings)
        {
            var value = settings.Component;
            return new(world, Engine.Api->ui_label_attach(world.Checked, element.Handle, 0, &position.x, &value, (uint)sizeof(Components.WorldLabel)));
        }

        public static void Move(LabelHandle handle, Vec3d position)
        {
            if (handle.Owner.IsValid) Engine.Api->ui_label_move(handle.Owner.Checked, handle.Id, &position.x);
        }

        public static void Detach(LabelHandle handle)
        {
            if (handle.Owner.IsValid) Engine.Api->ui_label_detach(handle.Owner.Checked, handle.Id);
        }

        public static uint KeepOut(World world, Element element) => Engine.Api->ui_label_keep(world.Checked, element.Handle);
        public static void RemoveKeepOut(World world, uint id) => Engine.Api->ui_label_release(world.Checked, id);
        public static void Settle(World world) => Engine.Api->ui_label_settle(world.Checked);
    }
}
