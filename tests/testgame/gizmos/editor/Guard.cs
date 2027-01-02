using Jage;
using Jage.Editor;

public static class Guard
{
    [GizmoDrawer(typeof(Patrol))]
    public static void Path(GizmoChunk<Patrol> guards, GizmoWriter draw)
    {
        draw.Rgba = 0xff70ec65;
        draw.Pickable = true;
        draw.Width = 2;
        for (int i = 0; i < guards.Count; i++)
        {
            if (!draw.Begin(i)) continue;
            ref readonly Patrol guard = ref guards[i];
            draw.Line(Vec3.Zero, guard.next);
        }
    }

    [GizmoDrawer(typeof(Patrol), SelectedOnly = true)]
    public static void Sight(GizmoChunk<Patrol> guards, GizmoWriter draw)
    {
        for (int i = 0; i < guards.Count; i++)
        {
            if (!draw.Begin(i)) continue;
            ref readonly Patrol guard = ref guards[i];
            draw.Rgba = 0xff6edaff;
            draw.Width = 2;
            Vec3 eye = Vec3.Up * 1.6f;
            draw.Cone(eye + Vec3.Right * guard.range, eye, guard.range * 0.32f);
            draw.Label(eye, "Lookout");
            draw.Radius(nameof(Patrol.range), eye, Vec3.Right, guard.range);
            draw.Point(nameof(Patrol.next), guard.next);
        }
    }
}
