---
title: Bring a real landscape into a world
summary: Turn elevation sheets (GeoTIFF, BigTIFF or XYZ) into a streamed world's terrain, extract trees and building outlines from surface minus ground, locate coordinates and ship required data credits.
category: user-guide
level: intermediate
minutes: 12
---

# Bring a real landscape into a world

Public elevation surveys come as tiled ground sheets (bare earth) and surface sheets (ground plus trees and roofs) in GeoTIFF, BigTIFF or plain XYZ text files. You can cut any area by survey coordinates straight into a streamed world, keep its coordinate grid for placing landmarks, extract tree points and building outlines, and carry the survey's attribution line into your built game.

You need a project with a streamed world (for example `valley`) and elevation sheets in a projected metric grid such as UTM. If your files use longitude and latitude degrees or another projection, convert them to a projected metric grid first (see chapter 18 of the manual).

## Step 1: Check your sheets before writing

Open the **Terrain** window on your world and switch to the **Real Place** tab, or inspect the files from the command line:

```sh
jage terrain survey --inspect --ground survey/ground --surface survey/surface --sample 1 --json
```

Inspect reads sheet headers, checks that every sheet shares one projected metric grid, shows the covered easting and northing bounds, height range, chunk layout and estimated disk size, and warns if your requested frame reaches outside the sheets.

- Every ground and surface sheet must share one projected metric EPSG code. Geographic degree grids (such as EPSG 4326) are refused with the file name and code.
- Plain XYZ files carry no projection header, so pass `--crs <epsg>` (or fill **CRS** in the **Real Place** tab) when importing XYZ without a companion GeoTIFF.

## Step 2: Frame the area in the editor or from the command line

Save your world first. **Bring In** replaces the heights of the imported chunks and removes their old paint, blends, holes, sculpt layers and survey trees. Keep a copy of the world if you need those edits. The importer prepares the files beside their destinations before installing them, so allow space for both sets of files.

In the **Real Place** tab:

1. Enter the ground folder or files under **Ground**, and optional surface sheets under **Surface**.
2. Enter **Sample (m)** for the inner grid spacing, optional **Ring (m)** for surrounding lower-detail hills, **Conv (deg)** for grid convergence when known, and **Credit** for the survey provider's attribution line.
3. Click **Inspect** to draw every sheet's footprint on the coverage map.
4. Drag inside the highlighted crop frame to shift **Origin E** and **Origin N**, or drag its bottom-right handle to resize **Size (m)**.
5. Turn on **Fill gaps** if small no-data holes inside the sheets should be filled smoothly.
6. Click **Bring In**. The import runs in the background. The Scene view frames the new ground with its painted layers. Below the coverage map, the Terrain panel shows elevation from green (low) to light grey (high), with shaded slopes, tree circles and building outlines. If the world has no lights or Environment, the view switches to **Neutral light**. To return to the overview, click **Terrain** on the world row in the Hierarchy and press **F**.

Open **Layers** to paint over the result. A new landscape starts with meadow on gentle slopes and rock on steep ones. The Scene view uses the world's sun and sky. Fly down into a valley to see the horizon.

From the command line:

```sh
jage terrain survey . valley --ground survey/ground --surface survey/surface --origin 500000,5600000 --size 2048 --sample 1 --ring 512,4 --credit "Open Elevation Data" --fill-gaps
```

## Step 3: Check borders, seams and coordinates

After bringing in a landscape, inspect the world terrain and verify every chunk border and corner:

```sh
jage terrain info . valley
jage terrain validate . valley --json
jage terrain seams . valley --json
```

The world keeps the survey's metric grid without reprojection, with `+X` east, `+Y` up and `+Z` south. Convert between survey coordinates and world metres in either direction:

```sh
jage terrain locate . valley --survey 500420,5600850
jage terrain locate . valley --world 420,-850
```

## Step 4: Use the extracted trees and buildings

When surface sheets are given beside ground sheets, `surface - ground` separates buildings and trees while rejecting cars, thin power lines and narrow bridges:

- **Trees** are stored per chunk in `chunks/<key>/survey.trees`, sorted and carrying position, ground height, tree height, crown diameter and a confidence score from 0 to 1. `jage terrain info . valley --json` prints tree totals and a sample slice.
- **Buildings** are written to `survey/buildings.surveybuildings.json` below the world folder with centroid, ground height, eaves height, ridge height, footprint area, simplified counter-clockwise outline and confidence score.
- **Preview** is written to `survey/preview.png` below the world folder as a shaded-relief map with tree circles and building outlines.

## Step 5: Ship the data credit

Many public elevation datasets require attribution in shipped software. Set `--credit` (or **Credit** in the **Real Place** tab) to store the attribution line on the world's terrain block.

When you run `jage build`, the build:

1. Lists every shipped world's data credit in its output and under `data_credits` in `--json`.
2. Appends a **Data sources** section to `THIRD_PARTY_NOTICES.txt`.
3. Checks `assets/ui/credits.json` and warns if the file is missing or lacks any world's credit line, so you can add it to your in-game credits screen before release.

## Automate from the editor CLI or MCP

The same actions run headlessly or from an agent connected through `jage mcp`:

```sh
jage edit terrain.survey.inspect --project . ground='["survey/ground"]' sample=1
jage edit terrain.survey --project . world=valley ground='["survey/ground"]' origin_east=500000 origin_north=5600000 size=2048 sample=1
jage edit terrain.locate --project . world=valley east=500420 north=5600850
```

## What next

- [Paint a forest](10-paint-a-forest.md) to dress areas by hand with prefab paint sets.
- Chapter 42 of the manual holds the engine reference for survey formats, limits, classification rules and world coordinates.
- Chapter 18 of the manual covers coordinate frames and reprojection.
