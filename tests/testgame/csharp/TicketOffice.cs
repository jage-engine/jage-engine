#if JAGE_ENGINE_SERVICES
using System;
using Jage;
using Jage.Components;
using Jage.Rendering;
using Jage.UI;

namespace TestGame
{
    public sealed class TicketOffice : ISystem
    {
        private Entity _sign, _clerk, _terminal;
        private int _frames, _tickets;
        private readonly Ray _tap = new(new Vec3(0.61f, 1.28f, 3), new Vec3(0, 0, -1));

        public void Declare(SystemBuilder b) => b.Name("tg-ticket-office").Group(SystemGroup.Presentation);

        private static Entity First<T>(World world) where T : unmanaged, IComponent
        {
            using var query = world.Query<T>();
            foreach (var chunk in query.Chunks) if (chunk.Entities.Length > 0) return chunk.Entities[0];
            return Entity.Null;
        }

        private static Material Paint(float r, float g, float b)
        {
            var paint = new Material("Unlit");
            paint.SetColor("_BaseColor", new Color(r, g, b));
            return paint;
        }

        private static void Furnish(World world)
        {
            void Part(Material paint, float x, float y, float z, float w, float h, float d, PrimitiveShape shape = PrimitiveShape.Cube)
            {
                Entity e = Primitives.Create(world, shape);
                world.Set(e, new Transform { position = new Vec3(x, y, z), rotation = Quat.Identity, scale = new Vec3(w, h, d) });
                Renderers.SetMaterial(world, e, paint);
            }
            var pine = Paint(0.045f, 0.18f, 0.19f);
            var night = Paint(0.012f, 0.035f, 0.055f);
            var brass = Paint(0.96f, 0.51f, 0.13f);
            var timber = Paint(0.43f, 0.18f, 0.08f);
            var cream = Paint(0.95f, 0.82f, 0.57f);
            var sea = Paint(0.14f, 0.48f, 0.58f);
            Part(sea, 0, 1, -3, 10, 1.5f, 0.1f);
            Part(cream, 0, 2.5f, -0.5f, 6, 0.88f, 0.2f);
            Part(pine, 0, 2.36f, -0.32f, 3.64f, 0.60f, 0.18f);
            Part(brass, 0, 2.05f, -0.3f, 4.2f, 0.04f, 0.25f);
            for (int i = -1; i <= 1; i++) Part(pine, 1.63f * i, 1, -0.54f, 0.11f, 2.1f, 0.19f);
            Part(timber, 0, 0.46f, 0.1f, 4.4f, 0.92f, 0.58f);
            for (int i = -10; i <= 10; i++) Part(pine, i * 0.22f, 0.48f, 0.4f, 0.21f, 0.87f, 0.02f);
            Part(night, 0, 0.9f, 0.1f, 4.5f, 0.09f, 0.72f);
            Part(brass, 0, 0.96f, 0.1f, 4.6f, 0.07f, 0.76f);
            Part(night, 0.61f, 1.28f, 0.18f, 1.05f, 0.57f, 0.16f);
            Part(pine, 0.61f, 1.28f, 0.264f, 0.98f, 0.5f, 0.01f);
            var skin = Paint(0.75f, 0.34f, 0.17f);
            Part(night, -0.64f, 1, -0.16f, 0.6f, 0.62f, 0.41f, PrimitiveShape.Sphere);
            Part(brass, -0.64f, 1.08f, 0.05f, 0.035f, 0.035f, 0.025f, PrimitiveShape.Sphere);
            Part(brass, -0.64f, 1.16f, 0.03f, 0.035f, 0.035f, 0.025f, PrimitiveShape.Sphere);
            Part(skin, -0.64f, 1.42f, -0.12f, 0.36f, 0.39f, 0.34f, PrimitiveShape.Sphere);
            for (int i = -1; i <= 1; i += 2) {
                Part(night, -0.64f + i * 0.067f, 1.43f, 0.04f, 0.027f, 0.04f, 0.02f, PrimitiveShape.Sphere);
                Part(skin, -0.64f + i * 0.2f, 1.005f, 0.05f, 0.14f, 0.11f, 0.16f, PrimitiveShape.Sphere);
            }
            Part(night, -0.64f, 1.59f, -0.12f, 0.43f, 0.17f, 0.39f, PrimitiveShape.Sphere);
            Part(brass, -0.64f, 1.545f, 0, 0.42f, 0.033f, 0.25f);
        }

        public void OnStart(World world)
        {
            _sign = First<WorldText>(world);
            _clerk = First<WorldLabel>(world);
            _terminal = First<WorldPanel>(world);
            Furnish(world);
            var panel = WorldPanels.Document(world, _terminal);
            var button = new Button { Text = "Buy ticket" };
            panel.AddStyle(new StyleSheet("ticket", "Button { width: 100%; height: 100%; font-size: 68px; background-color: #e6b951; color: #10293a; }"));
            panel.Root.Add(button);
            button.Clicked += () => {
                _tickets++;
                button.Text = "Ticket issued";
                WorldTexts.SetText(world, _sign, "FERRY   /   09:40");
                WorldLabels.SetText(world, _clerk, "Mira");
            };
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            var world = ctx.World;
            if (++_frames == 4) WorldPanels.Pointer(world, _tap, PointerKind.Down, 16);
            if (_frames == 5) WorldPanels.Pointer(world, _tap, PointerKind.Up, 16);
            if (_frames == 12 && _tickets == 1 && WorldLabels.TryGetState(world, _clerk, out var plate) && plate.Shown)
                Console.WriteLine("ticket office issued one ticket");
        }
    }
}
#endif
