---
title: Draw your own gizmo
summary: Give a guard a patrol route and drag its destination in the Scene view.
category: user-guide
level: beginner
minutes: 5
---

# Draw your own gizmo

Give a guard somewhere to walk. A green line will show its next destination even when another object is selected. Select the guard to drag the end of the line.

## Step 1: Give the guard a destination

In a C# game, save this component as `source/Patrol.cs`.

```csharp
using Jage;

[Component("GuardPatrol")]
public partial struct Patrol
{
    public float range;
    public Vec3 next;
}
```

## Step 2: Draw the line

Create `editor` beside `source`. Save this drawer as `editor/Guard.cs`.

```csharp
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
            draw.Point(nameof(Patrol.next), guard.next);
        }
    }
}
```

## Step 3: Drag it in the Scene view

1. In a project whose code you trust, choose **Tools > Trust Editor Extensions**. Run **Tools > Sync Script Components**.
2. Select an object with a Transform. Add **GuardPatrol** in the Inspector and set **next** to (3, 0, 0). The line runs three metres to the object's right. A zero destination would leave both ends together.
3. Choose the Select tool and drag the diamond at the end of the line. Watch **next** change. Undo once to return to the start. In the 2D view try the same drag with cell snapping on.
4. Deselect the guard and click the green line to select it again. Turn **Guard.Path** off and on under **View > Overlays**.

## How the drawer works

`Begin` chooses the object that owns each line. It skips hidden rows. The editor shows field handles only on selected objects you can edit. To hide the entire line until selection, add `SelectedOnly = true` after `typeof(Patrol)` in the attribute.

If the line is missing, check `extension.list` for `Guard.Path`. Fix any reported error and rebuild. Run `gizmo.list type=GuardPatrol` to see the submitted points.

The test game in `tests/testgame/gizmos/editor/Guard.cs` adds a sight cone with a second handle for **range**. See [Gizmos in C#](../manual/14-editor.md#gizmos-in-c) for the visibility switches.
