---
title: Paint a forest
summary: Collect trees, ferns and rocks in a paint set, paint them over terrain and rocks, thin them out and grow the wood again from another seed.
category: user-guide
level: beginner
minutes: 10
---

# Paint a forest

Placing trees one by one takes days, and it looks like it. With **Paint Objects** you drag a brush over the ground, and trees, bushes, undergrowth and rocks appear by rules you set. Each one stays an ordinary object that you can select, move and delete.

You need a project with a scene that has some ground: terrain, a rock or a plain slab. You also need models of a tree and a fern (see [Bring a Blender model into your game](02-blender-models.md)).

## Step 1: Make prefabs

The brush paints prefabs. Place a tree model in the scene, then drag its object from the **Hierarchy** into the **Prefabs** folder of the **Project** panel. Do the same with the fern.

If the player should not walk through the trunk, open the tree's prefab, select its top object and use `Add Collider` from the palette (`Cmd+K` or `Ctrl+K`). The new collider is a box around the whole tree with its crown, so give it the size of the trunk: set `shape` to `Capsule`, `size` to the width, the height and the width of the trunk, and `center` to half the height. For a trunk 0.4 metres wide and 3 metres high that is `size` `0.4`, `3`, `0.4` and `center` `0`, `1.5`, `0`. Every painted tree brings its collider along.

Name the prefabs after what they are, for example `Pine`, `Fern` and `Rock`. The editor reads from the name whether something is a tree, a bush, undergrowth or a rock, and gives it fitting rules.

## Step 2: Make a paint set

1. Click **Paint Objects** in the toolbar of the Scene view. It is the button with the trees, beside Terrain.
2. A bar opens below the toolbar. Click **Edit Set** in it. The **Paint Objects** panel opens.
3. Drag your prefabs from the **Project** panel onto the panel.

They show up as pictures. The set is called `Forest` and is a file in `assets/paint`, so your team gets it with the project. **New Set** makes another one, **Save As** copies this one.

## Step 3: Paint

Move the pointer over the ground. A ring lies on the surface and shows the size of the brush. Hold the left mouse button and drag: the wood grows under the brush.

- `[` and `]` make the brush smaller and larger. With `Shift` they change the density.
- **Soft Edge** in the bar thins the wood out towards the edge of the brush.
- Drag over the same place as often as you like. It does not get crowded; only a higher density adds more.
- `Cmd+Z` on macOS or `Ctrl+Z` on Windows takes a whole stroke back, also one you just let go that still grows.
- `Escape` drops a stroke you do not like while you drag.

The brush paints on rocks and bridges as well. **Paint On** in the panel switches that off.

## Step 4: Set the rules

Click the picture of the tree in the panel. Below it stand its rules. Try these first.

- **Spacing** sets the metres between two trees.
- **Size** sets the smallest and the largest tree. A range from 0.8 to 1.3 looks natural.
- **Slope** keeps trees off steep ground. Rocks start with a wider range.
- **Ground Layers** lets ferns grow on the forest floor and not on the road.
- **Water** keeps trees away from the shore, or brings reeds close to it.

The bar says after each stroke how many places a rule left out. When a stroke paints nothing, the reason stands there.

## Step 5: Thin out, replace and erase

The bar has four modes, as buttons.

| Mode | What it does |
|---|---|
| **Paint** | Adds objects |
| **Erase** | Takes painted objects away. `Shift` does the same in every mode |
| **Thin Out** | Leaves fewer of them, still evenly spread. **Leaves** sets how many |
| **Replace** | Puts other prefabs of the set in the same places |

Click a picture and choose **Only This One** to work with one kind alone, for example to thin out the ferns and keep the trees.

## Step 6: Move a tree by hand

End the tool with `Escape`, then click a tree and move, turn or delete it like any other object. In the **Hierarchy** the painted objects lie folded in an object with the name of the set. A large wood fills several: `Forest`, `Forest 2` and so on.

Hide or lock objects in the Hierarchy to protect them: the brush leaves them alone in every mode.

## Step 7: Grow the wood again

You changed the rules, or you want to see another wood in the same place. Open the panel, go to **Paint Again**, type another seed or a density and click the button. The same strokes grow anew, all in one undo step.

Trees you moved stay where you put them, and places you cleared by hand stay clear. Each stroke grows on what it was painted on, whatever **Paint On** says by now. Where the ground under a stroke is hidden, missing or still loading, the wood there stays as it is and the Console says so.

## Step 8: Paint from the command line or with an agent

Every action of the brush is also a command. With the editor closed, run for example:

```sh
jage edit paint.palette --project . set=Forest
jage edit paint.stroke --project . --scene main set=Forest area='[0,0,80,60]' density=0.7
jage edit paint.thin --project . --scene main set=Forest only=Fern area='[0,0,40,60]' density=0.2
jage edit paint.again --project . --scene main set=Forest seed=7
```

An area is two corners in metres: x and z of the first, then of the second. An AI agent connected through `jage mcp` gets the same commands as tools.

## A river at the edge of the wood

1. Click the river surface in the Scene view or select the river in the Hierarchy. In **Water**, click **Meadow River**. This fills both banks. Use **Mountain Stream** for more large stones, **Lake Shore** for a broad beach or **Built Quay** for blocks.
2. Check the strip behind the stones. The ready rules use a ground layer named **Gravel** and a cover with a single plant named **Grass**. If your world calls them something else, change the names in `assets/water/banks/meadow-river.bank.json` and click **Lay Bank**.
3. Move a point of the river. The stones follow. A tree you painted by hand stays put.

To keep the stone nearest a path out of the way, use the river's id and the path's X and Z in metres:

```sh
jage edit water.bank --project . --scene main id=aaaaab at='[14,7]' delete=true
```

Chapter 37, "Dress both banks", shows how to move a stone or add one by hand.

## What next

- [Lighting and materials](05-lighting-materials.md) brings light into the wood.
- Grass and flowers by the thousand grow in vegetation cells, chapter 48 of the manual.
- The engine reference for the brush is chapter 14 of the manual, "Paint Objects".
