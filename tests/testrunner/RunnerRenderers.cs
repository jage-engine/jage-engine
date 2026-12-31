// The test runner's renderer fixtures: the server profile has no renderer components, RunnerFixture.csproj leaves this file out there.
using System;
using Jage;
using Jage.Testing;

namespace RunnerFixture
{
    // an imported mesh's materials (manual 15, "Submeshes of an imported mesh"): primitive i draws entry i, entry 0 is material
    public class RunnerPassingRenderers
    {
        [Test]
        public void MaterialsOfAnImportedMeshRoundTripAndEntryZeroIsTheMaterial()
        {
            var w = TestRun.World;
            Entity e = w.Create<Jage.Components.MeshRenderer>();
            w.Get<Jage.Components.MeshRenderer>(e).mesh.id = 0x5151;
            Jage.Rendering.Material wood = Jage.Rendering.Material.Of(0xa1)!, glass = Jage.Rendering.Material.Of(0xa2)!, steel = Jage.Rendering.Material.Of(0xa3)!;
            ulong Entry0() => w.GetBuffer<AssetRef>(e, Jage.Components.MeshRenderer.materialsField)[0].id;
            Jage.Rendering.Renderers.SetMaterials(w, e, new Jage.Rendering.Material?[] { wood, glass });
            var got = Jage.Rendering.Renderers.Materials(w, e);
            Expect.True(got.Length == 2 && got[0] == wood && got[1] == glass, "SetMaterials then Materials: {0} entries", got.Length);
            Expect.True(w.Read<Jage.Components.MeshRenderer>(e).material.id == 0xa1 && Entry0() == 0xa1, "material and entry 0 both wood");
            // Bug: SetMaterial wrote material alone and entry 0 kept wood
            Jage.Rendering.Renderers.SetMaterial(w, e, steel);
            got = Jage.Rendering.Renderers.Materials(w, e);
            Expect.True(got[0] == steel && got[1] == glass && Entry0() == 0xa3, "SetMaterial moves entry 0: {0:x}", Entry0());
            // one material empties the list
            Jage.Rendering.Renderers.SetMaterials(w, e, new Jage.Rendering.Material?[] { glass });
            Expect.True(w.GetBuffer<AssetRef>(e, Jage.Components.MeshRenderer.materialsField).Length == 0 && Jage.Rendering.Renderers.Materials(w, e).Length == 1, "one material, no list");
            w.Destroy(e);
        }

        // an index is 16 or 32 bits: a wider type is refused with its name, not read as its low 32 bits
        [Test]
        public void AnIndexBufferOfAnotherWidthIsRefusedWithItsType()
        {
            var mesh = new Jage.Rendering.Mesh();
            mesh.SetIndexBufferParams(3, Jage.Rendering.IndexFormat.UInt32);
            var e = Expect.Throws<ArgumentException>(() => mesh.SetIndexBufferData((ReadOnlySpan<long>)new long[] { 0, 1, 2 }, 0, 0, 3));
            Expect.True(e.Message.Contains("Int64", StringComparison.Ordinal), "the message names the type: {0}", e.Message);
            mesh.SetIndexBufferData((ReadOnlySpan<ushort>)new ushort[] { 0, 1, 2 }, 0, 0, 3);
            mesh.Destroy();
        }

        // the view volume of a camera: its planes, and the planes of its mirrored corners (the frame converted code keeps), keep a box ahead and cull the rest
        [Test]
        public void ACamerasFrustumKeepsABoxAheadAndCullsBoxesBehindBesideAndBeyondTheFarPlane()
        {
            var w = TestRun.World;
            Entity cam = w.Create<Jage.Components.Transform, Jage.Components.Camera>();
            ref var c = ref w.Get<Jage.Components.Camera>(cam);
            c.aspect = 2f;
            c.near_plane = 0.5f;
            c.far_plane = 50f;
            Vec3 ahead = Jage.Rendering.Cameras.ViewportToWorldPointFromBottom(w, cam, new Vec3(0.5f, 0.5f, 10f));
            Vec3 left = Jage.Rendering.Cameras.ViewportToWorldPointFromBottom(w, cam, new Vec3(0f, 0.5f, 10f)) - ahead;
            Bounds Box(Vec3 at, Func<Vec3, Vec3> frame) => new() { center = frame(at), extents = new Vec3(0.1f, 0.1f, 0.1f) };
            foreach (bool mirrored in new[] { false, true })
            {
                Func<Vec3, Vec3> frame = mirrored ? v => new Vec3(v.x, v.y, -v.z) : v => v;
                var planes = new Plane[6];
                if (mirrored)
                {
                    var corners = new Vec3[8];
                    for (int i = 0; i < 8; ++i)
                        corners[i] = frame(Jage.Rendering.Cameras.ViewportToWorldPointFromBottom(w, cam, new Vec3((i & 1) != 0 ? 1f : 0f, (i & 2) != 0 ? 1f : 0f, (i & 4) != 0 ? c.far_plane : c.near_plane)));
                    Jage.Rendering.Frustums.FromCorners(corners, planes);
                }
                else
                {
                    planes = Jage.Rendering.Frustums.Planes(w, cam);
                }
                string which = mirrored ? "the mirrored frame" : "JAGE's frame";
                Expect.Equal(6, planes.Length);
                Expect.True(Jage.Rendering.Frustums.Intersects(planes, Box(ahead, frame)), "a box ahead in " + which);
                Expect.False(Jage.Rendering.Frustums.Intersects(planes, Box(ahead * -1f, frame)), "a box behind in " + which);
                Expect.False(Jage.Rendering.Frustums.Intersects(planes, Box(ahead + left * 3f, frame)), "a box far to the left in " + which);
                Expect.False(Jage.Rendering.Frustums.Intersects(planes, Box(ahead * 8f, frame)), "a box beyond the far plane in " + which);
            }
            var onto = new Plane[6];
            Jage.Rendering.Frustums.Planes(w, cam, onto);
            Expect.Equal(Jage.Rendering.Frustums.Planes(w, cam)[4].distance, onto[4].distance, "the overload that fills the array gives the same planes");
            Expect.Throws<ArgumentException>(() => Jage.Rendering.Frustums.Planes(w, cam, new Plane[5]));
            w.Destroy(cam);
        }

        // bug: 8 km out a side plane's normal from a 0.115 m near edge of float corners tilted it by metres at the far plane
        [Test]
        public void AFrustumEightKilometresOutKeepsItsSidePlanesOnTheFarCorners()
        {
            var w = TestRun.World;
            Entity Camera(Vec3 at)
            {
                Entity cam = w.Create<Jage.Components.Transform, Jage.Components.Camera>();
                ref var t = ref w.Get<Jage.Components.Transform>(cam);
                t.position = at;
                t.rotation = Quat.Euler(-0.15f, 0.65f, 0f);
                if (!w.Has<Jage.Components.LocalToWorld>(cam)) w.Add<Jage.Components.LocalToWorld>(cam);
                w.Get<Jage.Components.LocalToWorld>(cam).value = Jage.Components.Mat4.TRS(t.position, t.rotation, new Vec3(1f, 1f, 1f));
                ref var c = ref w.Get<Jage.Components.Camera>(cam);
                c.fov = 60f;
                c.aspect = 16f / 9f;
                c.near_plane = 0.1f;
                c.far_plane = 1000f;
                return cam;
            }
            Entity home = Camera(new Vec3(0.25f, 10f, 0.75f)), away = Camera(new Vec3(8000.25f, 10f, 8000.75f));
            var planes = Jage.Rendering.Frustums.Planes(w, away);
            double worst = 0;
            for (int i = 0; i < 8; ++i)
            {
                Vec3 p = Jage.Rendering.Cameras.ViewportToWorldPointFromBottom(w, home, new Vec3((i & 1) != 0 ? 1f : 0f, (i & 2) != 0 ? 1f : 0f, (i & 4) != 0 ? 1000f : 0.1f));
                double x = p.x + 8000.0, y = p.y, z = p.z + 8000.0;
                foreach (int k in new[] { (i & 1) != 0 ? 1 : 0, (i & 2) != 0 ? 3 : 2 })
                    worst = Math.Max(worst, Math.Abs(planes[k].normal.x * x + planes[k].normal.y * y + planes[k].normal.z * z + planes[k].distance));
            }
            Console.WriteLine("frustum 8 km out: the corners of the view lie {0:G4} m from its side planes", worst);
            Expect.True(worst < 0.01, "the corners of the view lie on its side planes 8 km out: {0} m off", worst);
            w.Destroy(home);
            w.Destroy(away);
        }

        // a world-to-clip matrix with clip z from -w to w: the planes face inward with unit normals
        [Test]
        public void AClipMatrixGivesSixInwardPlanesThatCullAsItsVolumeDoes()
        {
            var clip = Jage.Components.Mat4.Identity;
            clip[2, 2] = -11f / 9f;
            clip[2, 3] = -20f / 9f;
            clip[3, 2] = -1f;
            clip[3, 3] = 0f;
            var planes = Jage.Rendering.Frustums.FromMatrix(clip);
            Expect.Equal(6, planes.Length);
            foreach (var p in planes) Expect.True(MathF.Abs(p.normal.Length - 1f) < 1e-5f, "a unit normal");
            Bounds Box(float x, float y, float z) => new() { center = new Vec3(x, y, z), extents = new Vec3(0.05f, 0.05f, 0.05f) };
            Expect.True(Jage.Rendering.Frustums.Intersects(planes, Box(0, 0, -5)), "inside, looking down -z");
            Expect.False(Jage.Rendering.Frustums.Intersects(planes, Box(0, 0, -0.5f)), "in front of the near plane");
            Expect.False(Jage.Rendering.Frustums.Intersects(planes, Box(0, 0, -11)), "beyond the far plane");
            Expect.False(Jage.Rendering.Frustums.Intersects(planes, Box(6, 0, -5)), "right of the volume");
            Expect.False(Jage.Rendering.Frustums.Intersects(planes, Box(-6, 0, -5)), "left of the volume");
            Expect.False(Jage.Rendering.Frustums.Intersects(planes, Box(0, 6, -5)), "above the volume");
            Expect.False(Jage.Rendering.Frustums.Intersects(planes, Box(0, -6, -5)), "below the volume");
            Expect.True(Jage.Rendering.Frustums.Intersects(planes, Box(4.9f, 0, -5)), "a box on the side plane's edge still touches the volume");
            // left, right, bottom, top, near, far
            Expect.True(planes[0].normal.x > 0 && planes[1].normal.x < 0 && planes[2].normal.y > 0 && planes[3].normal.y < 0 && planes[4].normal.z < 0 && planes[5].normal.z > 0, "every normal points into the volume");
            Expect.Throws<ArgumentException>(() => Jage.Rendering.Frustums.FromMatrix(clip, new Plane[3]));
        }
    }
}
