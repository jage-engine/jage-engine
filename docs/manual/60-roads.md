# 60 - Road networks

## Game guide - Draw a connected route

A network file holds the lines of the ways, what each is made of and where they meet. Use a single spline (chapter 36) for a path that stands alone.

### Write the first way

Save this as `roads/test.network.json`. Run `jage network check roads/test.network.json` from the project folder. Use `jage network show roads/test.network.json` to see the network with the survey and your changes together. Both commands leave your files alone.

```json
{"format":"jage-network","version":1,"base":[],
"nodes":[],
"ways":[
 {"id":"w1","kind":"lane","from":null,"to":null,"points":[
  {"id":"p1","at":[0.000,0.000],"y":1.000,"dir":90.000},
  {"id":"p2","at":[10.000,0.000],"y":1.000,"dir":90.000},
  {"id":"p3","at":[20.000,-10.000],"y":1.500,"dir":180.000}
 ]}
],
"stretches":[
 {"id":"s1","on":"w1","from":"p2+1.000","to":"p3-1.000","as":"bridge","set":{"thick":0.550}}
],
"things":[],"fields":[],"areas":[],"edits":[]}
```

This way runs east for ten metres, then turns left through a quarter circle. Write ground positions as `[x,z]` in metres. East is positive x and south is positive z. A direction of 0 degrees faces south, 90 faces east and 180 faces north. Facing east, a positive sideways distance goes north. Leave out `dir` to follow the circle through neighbouring points.

Give a point a fixed height with `y`, or a height above the ground with `lift`. With neither, it follows the ground within the kind's climb limit. For a line independent of terrain, set every height. Use `l` and `r` for measured distances to the left and right edges. Widths change evenly between measurements.

`p2+1.000` means a metre along the way from p2. Move p2 and that place moves too. A negative distance counts back. Keep the point ids when moving points.

### Choose ends and kinds

Use `null` for a free end. To meet at a node, add an entry like `{"id":"n1","at":[0,0],"y":1}` to `nodes` and use `"from":"n1"`. Use `"as":"roundabout"` with `set` values such as `across`, `apron`, `lanes`, `splitters` and `crossings` for a ring.

To attach to an existing way, use `"from":{"on":"w1","at":"p2+2.000","side":"left","join":"mouth"}`. Omit `side` for the centre. A `merge` needs a positive `taper` in metres. The other way stays whole. Provide at least two distinct positions counting the ends. A chain of attachments needs a way that stands on its own.

Choose `mountain-road`, `town-street`, `village-street`, `lane`, `farm-track`, `footpath`, `stair`, `stream`, `railway`, `wall`, `fence`, `railing`, `guard-rail` or `hedge`. For your own kind, put a file like this in `roads/kinds/pair.waykind.json` and use `"kind":"pair"`.

```json
{"format":"jage-waykind","version":1,"name":"pair",
 "strips":[{"type":"lane","use":"drive","direction":"backward","width":3.000},
           {"type":"lane","use":"drive","direction":"forward","width":3.000}],
 "fall":0.02,"maxClimb":0.12,"rounding":6.000,"speed":50,"minRadius":10.000,"corner":6.000,
 "cut":1.000,"fill":1.5,"wall":3.000,"bridge":6.000,"tunnel":8.000}
```

Read the strips from left to right. A strip is a lane, kerb, pavement, verge, ditch or track. A lane has a use and direction. Give a kerb its height. Fall and climb are rise per metre. Rounding is the length over which a change of climb softens. Speed is in km/h. Radius, cut depth and the thresholds for a wall, bridge and tunnel are metres. Fill is horizontal run per metre of height.

Change a section with a stretch on the way. Set its `as` to `ground`, `bridge`, `tunnel` or `wall` and put changed properties in `set`.

| Kind field | Range | Default | What it sets |
|---|---|---|---|
| `corner` | 0.4 to 60 m | 6 m | Radius where two carriageway edges meet. The smaller of the two kinds wins. |

The starting radii are 3 m for `lane` and `farm-track`, 4 m for `village-street`, 6 m for `town-street` and 10 m for `mountain-road`. To change one corner, set the pair in the area's `corners`, for example `"w1|w2":4`. Either order of the ways works.

### Put a wall beside a walk

Add `barrier` to the way. Choose the side as you face along it. A wall with a railing has a low stone base. **Measure railHeight from the surface people stand on**, including the cap in that metre. The default is 1 m. Give a higher wall enough room for the rails.

```json
{"id":"walk","kind":"footpath","from":null,"to":null,
 "points":[{"id":"a","at":[0,0],"y":0},{"id":"b","at":[80,0],"y":0}],
 "barrier":{"kind":"wall","side":"right","railing":true,"railHeight":1,"piers":true}}
```

For two walks on different levels put the wall on the **lower** walk. Replace the barrier above with `{"kind":"wall","side":"left","upper":"high"}`. Add this way beside it.

```json
{"id":"high","kind":"footpath","from":null,"to":null,
 "points":[{"id":"a","at":[0,-3.5],"y":0.3},{"id":"b","at":[80,-3.5],"y":3}]}
```

The wall starts at the lower edge and fills the space to the near edge of the upper walk. Its cap meets that walk. Give it a positive `height` to raise the cap above the walk. A rail starts where the drop reaches 0.5 m. The wall stops where the levels meet. A stair or ramp crossing the wall makes an opening. Use `"upper":"ground"` instead of a way id for a bank of earth.

### Enclose a plot or leave a gate

Draw a way of kind `wall`, `fence`, `railing`, `guard-rail` or `hedge` to follow its centre. For a closed plot, put the kind inside the field's `barrier`. Start measuring at the first corner and follow the list in order. The last corner connects to the first.

```json
{"id":"yard","does":"green","line":[[0,0],[12,0],[12,7],[0,7]],
 "barrier":{"kind":"fence","height":1.1,"spacing":2,"depth":0.25,
 "openings":[{"at":4,"width":1.5,"gate":true},{"at":9,"width":1}]}}
```

The first opening has a moving leaf. The second leaves a gap for a door. Give each opening its centre `at` and full `width` in metres. Paths, roads and crossings make gaps automatically. Use `"gates":true` for gates there. Overlapping openings become one.

Posts divide each run evenly. Set `spacing` for the longest distance between posts and `depth` for the part below the ground. A wall slopes by default. Set `stepped` to true for level bays with steps in whole multiples of `course`. Set `cap` for the thickness of the coping. Use `piers` for supports along the wall. A fence has pickets by default. Choose `wire` for strands or turn off `pickets` for rails alone.

A hedge has a solid green body with leaf cards inside its width.

Run `jage network barriers roads/test.network.json` to count the posts, draws and triangles and see the gate pivots. It uses level ground at zero for any missing heights. For gameplay, call `RoadBarriers.Build(networkText)` once with the merged file, check `Ok` and use `Blocks` on the result. The ordered `Gates` give you the pivots. Pass the angles you draw in radians to `Blocks` so an open leaf blocks in its new position.


### Reserve space

- In `things`, give a single obstacle an `at` position and a `shape` such as `{"box":[3,4]}` or `{"round":0.5}`. Use `turn` in degrees for a box.

- Repeat it with `"row":{"on":"w1","from":"p1","every":5,"pair":2}` in place of `at`. Change one member with a separate thing carrying `"part":"t1/2"` for row t1.

- Use `tag` to match a scene object carrying `RoadNeeds`. In `needs`, set `clear` for the gap around it, `lane` for space to pass and `answer` for the response. Choose `round`, `island`, `split`, `narrow`, `step-back`, `stand` or `auto`.

- A field has a closed `line` of at least three ground positions. Its `does` is `road`, `island`, `pavement`, `green`, `water`, `parking` or `deck`. Give it a corner radius with `round`.

- An area records your junction choices. List ends such as `w1.from` under `holds`, radii such as `"w1|w2":4` under `corners` and the ways that yield under `waits`.

### Place things in Roads

Choose **Thing** and click in the plan to put down a foot. With **Move**, click its centre to inspect it or drag it to another place. The outline at the pointer follows each frame. The street beneath it is the last one that finished drawing. When the street changes, look for the kerb, the space to pass and the lines on the surface. Turn off Cut and Fill to see the surface.

Choose **Circle** and set the radius, or **Block** and set the width, depth and turn. For a corner of your own, type a list such as `[[-2,-1],[2,-1],[2,1],[0,2],[-2,1]]` in Custom outline.

**Road clearance (m)** sets the gap between the object and the edge of the road. **Lane width (m)** sets the minimum width a vehicle needs to pass. The two surrounding outlines show those distances. Choose **House or wall** for a building.

Under **How the road reacts**, **By itself** shows what the editor chose. A pillar at the edge might get a rounded kerb. A building corner can make the road shift sideways. To choose another response, select a drawing in the list.

Look beside the object, on the side facing away from the road, for its name and the change to the street. A warning triangle marks a problem. Look in **Checks** for the space available and the space needed.

Each line in the Inspector gives the road, the distance along it and the thing that asked for the change. Choose a check to go there. A lane check clears when you move the road or the obstruction.

To make a row, choose **Pillar Row**, pick its way and set Start and Distance in metres. Pair is the distance between two feet across the way. Set it to zero for a single line. Choose **Place row**.

A start of 20 and a distance of 33.333 on a 2000 m way give 60 places. The row is one entry in Roads and one Undo.

Click a foot and choose **Pillar Row** to edit the whole row or **This foot** to change just its outline, height, position or how the road reacts to it. Positive offsets go left and forward along the way. Lift measures from the ground under that foot.

The other foot can stand lower, change the road in another way or be absent. Use **Omit this foot** and the Restore button in Roads. Moving the way carries the row and its changes with it. **Use the row's values** clears one foot's changes.

Drag one object from the active Hierarchy onto the plan to place it and give it `RoadNeeds`. You can also add the component to a prefab. Each instance uses its values until you change one. The Inspector marks the inherited and own values separately.

The outline uses the lowest two metres of the collider or, without a collider, of the mesh. An upright capsule or cylinder gives a circle. A block follows its turn. A width or depth over 4 m selects **House or wall**.

Change the outline or that switch in Roads to keep a different choice for the tag. A shared tag gives all its instances the same outline. An object without a tag keeps its own choice. Save scene edits with the scene.

### End a way at a model

Use `"to":{"model":"m1","edge":"rim"}` or the same object in `from`. The two names identify a scene object and a row of points on its model. Keep the end point of the way at that edge. A model reference does not add another position. A saved row can look like this.

```json
{"model":"m1","edge":"rim","run":16.000,"points":[
 {"at":[20.000,-1.750],"height":0.120,"strip":"kerb face"},
 {"at":[20.000,-1.750],"height":0.000,"strip":"road"},
 {"at":[20.000,1.750],"height":0.000}
]}
```

List the points from the way's left to its right. Each strip runs up to the next point. Two points in the same ground position with different heights make a vertical face. The way returns to its own section over `run` metres. When the model is missing the check names the reference and the last row stays. A check without a scene tells you it could not verify the reference.

### Lower a kerb

Add this item to `crossings` to take a path across the road. Its line runs from one side to the other. The width is the full width along the road for a perpendicular crossing.

```json
{"id":"x1","line":[[6.000,-4.000],[6.000,4.000]],"width":4.000,"kerb":0.025,"run":1.000,"cut":true}
```

Set `cut` to false to stop at islands. Leave it true to cut them to road level. A height of zero leaves a line without a step. For a drive on just one side, add a stretch such as the first entry below. Add more stretches to change height along the way. Each `run` is the distance back to the usual kerb height on either side.

Where a crossing and a stretch overlap, the lower kerb wins. The check names both items once.

```json
[
 {"id":"s2","on":"w1","from":"p1+3.000","to":"p1+7.000","kerb":{"side":"left","height":0.015,"run":1.000}},
 {"id":"s3","on":"w1","from":"p1","to":"p2","strip":{"strip":"parking","right":-1.700,"left":-0.500}}
]
```

The second stretch marks a strip inside the carriageway. Choose `lane`, `parking`, `bus` or `cycle`. Both offsets are signed distances to the left of the centre line, so `right` is the smaller number. Parking bays are the parts left clear by obstacles. A field can also mark `lane` or `cycle`.

### Draw a town street

Choose `town-street` for two driving lanes between two paved walks. Use `village-street` for a walk on the right. Run `jage network street roads/test.network.json` to build the surface and see the triangle count, draws, mesh bytes, drains and checks. The command leaves the file alone. It uses ground height zero where the file gives no height.

Stripe spacing continues through intermediate points on the crossing line. A crossing paints stripes up to the gutter, lowers the stones on both sides and leaves a paved passage through an island. The stripes start again on the other side. The report names a waiting place shorter than 2 m and a step higher than 3 cm.

For a door or drive, use a kerb stretch with just the side. It lowers to 2.5 cm and takes a metre on either side to return to full height. Set the height to zero for a yard with a level border.

To give a street parking, widen the carriageway with `l` or `r` and give the added space to a strip. This example starts at point a and puts the parking on the left. Set `l` to 5.25 on the way. A post in the strip divides the row of bays. Leave at least 5 m between the clearances for a marked bay.

```json
{"id":"park","on":"w1","from":"a+10","to":"a+40",
 "strip":{"strip":"parking","right":3.25,"left":5.25}}
```

Use `bus` for one long bay or `cycle` for a bicycle lane. Put the ends that meet in the area's `holds` and the ways that must wait in `waits`. The approach then has a waiting line and an arrow. A foot with `answer` set to `stand` can divide a parking strip. Use `round` or `step-back` for a foot that moves the edge. Check the reported clear width before accepting a narrow walk.

Put these settings under `street` in the way kind. Change just part of the street with `set.street` on a stretch. Distances are in metres. Here a newly paved section keeps its lane paint and has no wear.

```json
{"id":"fresh","on":"w1","from":"a+10","to":"a+25",
 "set":{"street":{"age":0,"seed":12,"walkFall":0.015}}}
```

| Settings | Defaults in order | What they control |
|---|---|---|
| `gutter`, `depth`, `walkFall` | 0.4, 0.015, 0.02 | Channel width and depth, walk rise per metre away from it |
| `joint`, `seam`, `radius`, `slab` | 1, 0.008, 0.016, 0.45 | Stone length, joint width, front rounding and paving repeat |
| `crossing`, `low`, `run`, `passage`, `refuge` | 4, 0.025, 1, 0.8, 2 | Crossing width, low step, transition, minimum walk and waiting space |
| `rise`, `tread` | 0.16, 0.3 | Steps above the kind's `maxClimb` |
| `drain`, `every`, `cover`, `coverEvery`, `sink` | 0.32, 25, 0.55, 60, 0.006 | Grate width and spacing, cover diameter and spacing, recess |
| `line`, `dash`, `space`, `stripe`, `wait`, `arrow` | 0.12, 3, 6, 0.5, 0.4, 3 | Paint width, dash and gap, crossing stripe, waiting line and arrow length |
| `bay`, `border`, `gauge`, `tyre` | 5, 0.15, 1.55, 0.24 | Shortest bay, border width, distance between tracks and their width |
| `patchWidth`, `patchLength`, `crackLength` | 0.9, 1.3, 0.92 | Repair size and length of a crack |
| `age`, `seed`, `patchEvery`, `crackEvery` | 0.45, 1, 13, 7 | Wear from 0 to 1, whole number for variation and mean intervals at full wear |

### Move a group of feet

Give each foot its own id, position, turn and shape in `things`. Give all the feet of one structure the same `group` id. For an irregular outline use `"shape":{"line":[[-1,-1],[1,-1],[1,1],[0,2],[-1,1]]}`. These coordinates are local to the foot. The first is to the right of its direction and the second along it. The last point connects to the first. Moving the group keeps all relative positions and turns.

You can still change the answer for just one foot.

### Let several roads share one surface

Where roads meet, their arms, corners, islands and obstacles become one surface: one carriageway, one kerb line and one pavement. It does not matter how many arms there are, whether they share a centre or whether two of them come from almost the same direction.

- An arm that ends on another road joins it with a round corner. Give each corner its own radius.

- Two arms that leave in nearly the same direction share their carriageway until it is wide enough for both, then a pointed island begins between them.

- Where two such arms climb apart, a kerb or a wall stands between them. The problem list says which arms and how high it gets.

- Beside the edge, a pillar gets a kerb of its own if two lanes fit. In the middle it gets an island and the edges make room on both sides. Pillars that leave no lane between them share one island.

- A roundabout is an arm that is closed. Streets join it as they join any other road, also streets that have joined each other shortly before.

- A crossing lowers the kerbs over its width and cuts the islands it meets. A piece of an island narrower than 0.90 m is left out.

- A drive lowers one kerb. With a kerb height of 0 the edge stays as a line without a step.

- A parking or cycle strip lies level with the road. An obstacle in a parking strip breaks it, and what is left between two obstacles is a bay.

- A road can end at the edge of a finished model. The surface then holds exactly the points of that edge, and its width and height run over to the road's own within 16 m.

A place that cannot be had is named with both items, such as a pillar and the house that keeps the edge from moving out. The rest of the surface is still built. No surface may be steeper than the steepest arm plus 6 percent, and never steeper than 25 percent unless an arm is. A place above that is named too.

### Draw and shape roads

Open Window > Roads. Choose a new name ending in .network.json under roads/ and press New. Pick a kind, then click two places in the plan. Each further click extends the same way. Choose Draw again to start another way. Right-click ends the line. Start or finish on another centre line to make a mouth there.

Use Snap to cycle between nearby roads, directions at 15 degree intervals, the local contour, the steepest climb and free placement. The last two terrain directions use the open world's ground. Without a terrain the plan is level. Drag with the middle button to pan. Cut and Fill colours the road where its height is below or above the ground.

- Move a point by dragging it. With Join, pull a free end to another centre line.

- Split at a point or on the line between points. Select the piece you want to change in In This Network.

- Lift a point by dragging it up or down. With Widen drag the edge beside a point away from the centre or back towards it.

- Choose Roundabout and click a junction or a place inside a way. A new ring splits that way at the centre.

### Read the height profile and change a stretch

Choose a way in In This Network. Open Height Profile from Roads if it is closed. Drag a white point up or down to change its height. The bright line is the road, the thin line is the ground. The bands show bridges, walls and tunnels, and the vertical marks show junctions. The horizontal scale measures distance along the way in metres.

In Section choose From and To in point order. Use Bridge and Tunnel to set the chosen length to a bridge, a tunnel, a wall or ground. Press the lit button to clear that choice. The other settings on the same stretch stay. Choose a stretch in the network list to see its settings again.

Choose a point to change its height or either half width. Press Enter to apply a number. The blue dot removes an override. The diamond is for a survey change. Ground controls the slopes. Junction lists the attached roads, corner and waiting rules of the selected area. Beside the Road controls bridge edges and drains. Wear sets the age and track and crack sizes.

### Correct a survey in Roads

Open Window > Roads. Enter the hand file under roads/ and choose Open. Keep the imported base separate. Top View switches between the plan and your previous scene view. In the plan, drag empty ground to pan and use the wheel to zoom around the pointer.

Under Photograph enter the project path of a picture, for example roads/plan.png. Enter the outer corners in world metres as four numbers separated by commas, first the north-west x and z, then the south-east x and z. Choose Place. Use Strength to see the picture through the lines and Show to hide it. This picture belongs to the editor session alone.

The thin survey lines stay where the import put them. A solid edge was measured, a broken one was filled in. Pick a point to see the source and year in the Inspector. Choose a line in Checks or use Next to look straight down at it.

Read the distance along the named street from its start. For a narrow pavement the check gives the space left beside the obstacle and the width pedestrians need.

Drag the large junction point to move all the ends that meet there. Choose Go back to the survey to reverse a correction.

Without a photograph the grid gives distances in metres. Hover over a street name to see its identifier. Click into a kerb radius field and the corner between its two streets lights up on the map.

Done clears the current check. If two survey lines compete for a corner, Done records the corner pair and leaves the filled corners in the list. If an edit removes a check, choose Next before marking another one done. Repeat Next and Done to work through the list. Reopen the hand file after importing again.

On the keyboard hold Command and Shift (Control and Shift on other systems) and press T for Top View, J for Next and D for Done. Change these in Preferences. Undo and Redo restore the hand file, including the list of checks you finished.

### Keep survey changes separate

List survey files in `base`, for example `["roads/input.network.json"]`. Leave those files to the importer. In your file put changes in `edits`, such as `{"on":"k1.q1","set":{"y":2},"was":{"y":1}}`. Use `{"on":"k1.q2","drop":true}` to remove a point.

When the survey still says 1, your 2 holds silently. If it says 3, the check shows all three values. To keep 2, change `was` to 3. To take 3, remove that edit. If the survey now agrees with you, the report marks the change as matched. Saving the reconciled hand removes it. If an item disappears, its change stays inactive and the check names it.

### Import a street survey

1. Put the files of the survey into the project and keep them there.
2. Make the hand file `roads/town.network.json` and choose a new name for its base. The import writes only that base.
3. Save `table.json`. It says where each file comes from and what its columns mean.
4. Import, look at the result and print the credits.

The hand file starts with this content.

```json
{"format":"jage-network","version":1,"base":["roads/plan.network.json"]}
```

For example, save this as `lines.csv`. The two places with number 21 are the ends of the same way.

```csv
id,x,z,street,across
21,0,0,Market,7
21,200,0,Market,7
```

Save this as `table.json`. Give each source a stable name, the year of the data, the licence and the exact credit line to publish. The names under `columns` on the right are the ones in your file. Use `defaults` for values missing from a row.

```json
{"tolerance":0.10,"join":0.10,"sources":[
  {"file":"lines.csv","name":"plan","year":2024,"licence":"CC0-1.0","credit":"Sample street plan",
   "columns":{"name":"street","width":"across"},"defaults":{"kind":"town-street","lanes":2}}
]}
```

Run these commands from the project folder.

```sh
jage network import . roads/town.network.json --lines lines.csv --table table.json
jage network show roads/town.network.json
jage network credits roads/town.network.json
```

| Command | What it does |
|---|---|
| `jage network check` | Reports mistakes in a network file |
| `jage network show` | Shows the survey and your changes together, with the places to look at first |
| `jage network credits` | Lists the sources and the credit lines to publish |
| `jage network barriers` | Reports the walls, fences and railings of a network |
| `jage network import` | Turns survey files into the base of your network |

To import a new survey, replace the source file and repeat the import. Leave out `--table table.json` to use the table saved with the base. Give all files after `--lines`, separated by spaces. The report lists new, gone and moved items, joined ends and the changes under your edits. An open editor can reload the base named by `baseChanged`.

The hand file stays as you wrote it, even for an edit that agrees with the new survey.

Within a way, a point at a unique unchanged position keeps its id when you reverse the line or insert a vertex. If an old id would move an edit to an ambiguous point, the command names the edit and leaves the base intact.

### Prepare the survey files

- For local metres, use x and z. For a surveyed world, add `"world":"worlds/town","maxDistance":50` to the table and put the world's numeric `crs` on each file. Supply east and north in that order. The import uses the origin and scale in the world's `scene.json`. It refuses a different projection or a way more than the given metres outside the terrain.

- Check `bounds` for the two opposite corners in world metres, the distance between the centres and the greatest distance outside the grid.

- Use a GeoJSON FeatureCollection of LineStrings and Points, an ASCII DXF with LINE or open LWPOLYLINE entities with straight segments, or a CSV with a header. A DXF handle gives the id and `layerName` is the drawing layer. In CSV put consecutive vertices of a line together, one per row with the same id. Put the line's attributes on the first row.

- A centre line has `role` equal to `way` or empty. Give it a stable `id`. Map `kind`, `name`, full `width` in metres, `lanes`, `oneway`, `bridge`, `tunnel` and `layer` as needed. The command looks up the mapped kind in `roads/kinds` on the first import too, including the default `town-street`. Flags take yes or no, true or false, 1 or 0. Unmarked lines meet at the same level.

- Use a positive layer for a bridge and a negative one for a tunnel. An end near another line joins it within `join` metres. The fit and join distances both default to 0.10 m.

- For a surveyed edge give a line `role` equal to `kerb`, a `way` number and `side` equal to `left` or `right` as you travel the way. A way number can include the source name as in `plan/21`. Leave out the number to find the nearest centre line, or the side to find it by position. Use `corner` for a line around one junction corner.

- Give each corner line an id. It replaces the nearest estimated corner if every sample is less than twice the wider street's width from that estimate. A line outside this reach leaves the estimate in place and the warning names the line and nearest junction. A radius alone counts as filled.

- For a list of half widths use the columns `role,way,point,side,half,source,year,state`. A row such as `width,21,15,left,3.8,plan,2024,measured` starts 15 m along way 21 and applies up to the next row for that way and side in the same file or the end. Changing the credited source starts a new interval. Include every named source in the table, even a source without its own file. Without source, year and state a row counts as filled.

- A side without data takes half the stated width or the kind's carriageway width and counts as filled. A measured value wins over a filled one. The newer year wins a disagreement unless you give a source a higher integer `priority`.

- Use `thing` for a tree or a foot of a structure. Give each its own id, position, `turn` in degrees, `clear`, `lane` and `answer`. Use the same `group` on the feet of one structure. Choose a `shape` of `circle` with `radius`, `block` or `plinth` with `across` and `along`, or `line` with a list of local coordinate pairs in the point's GeoJSON properties. The first coordinate points right and the second along the turn.

- A GeoJSON Polygon with one closed ring gives the outline directly.

### Check what the import reports

- Record a comparison as `role,id,way,point,distance,against,when`, for example `check,8,21,45,0.4,photo,2025-11`. A point on a photograph can give x and z instead of the two distances. The import measures its distance from the centre line. The way and its junction keep the check over another import.

- Work down `review` in the import report or in `show`. Junctions with filled corners come first, then competing corner lines, disagreements and the largest measured differences. When two lines claim the same corner, the one whose farthest sample is closer to the estimate wins. Each other line gets a `corner` entry with its source and id in `line`, the winning line in `kept`, the junction in `on` and the two arms in `pair`.

- Each disagreement gives both sources and years, the length and the greatest difference in metres. Record a correction in the hand file. A point edit leaves other checks and disagreements on the way visible. To clear a particular check, set `corrected` on the way to a list of check ids. A corner pair such as `a|b` in the area's `corrected` clears that corner.

Keep the bases in `roads/` when building the game. The build carries their credits into `THIRD_PARTY_NOTICES.txt`, including sources that supplied only widths.


## Engine reference

`engine/roads` builds `jage_roads` in STRICT in all profiles. The headers are in `jage/roads`. The terminal actions use the same command registration as MCP `cli.network`, with `args` set to `check roads/test.network.json` or `show roads/test.network.json`. Check returns JSON with `ok`, `ways` and `problems`. Show adds `network`. Errors return 1, usage returns 2. File checking needs no terrain. The schema generates the inspector, C# component and enum for `RoadNeeds`. The document service uses the existing module service ABI (chapter 22).

### Document and changes

`read` reads a single file. `read_kind` reads a cross section. Supply project kinds to override ready kinds. `check` validates an in-memory document. Problems carry level, item, field and one sentence. Errors discard the affected item. A newer version discards the entire file. Extra fields travel with the owning object, including point data and nested values, as in chapter 03. An extra field keeps its own numbers and strings even when a nested name matches a road field. Neighbouring way points must remain distinct when saved to the nearest millimetre. The writer orders fields and ids, preserves strip and point order and uses three decimals for distances. It writes one row per item and a separate row for each point. `hand_id` draws ten characters from platform entropy for authoring. `survey_id` takes the low 50 bits of XXH64 of source, decimal number and decimal part separated by colons, in groups of five low bits first, after k or q. Point ids are local to the way.

The reader caps input at 8 MiB, nesting at 32, structural tokens at 600000, keys at 128 bytes, fields per object at 256 and entries per list at 65536. The command caps all reads together at 32 MiB, 64 surveys and 256 kind names. It reads referenced files below the project root. `reconcile` applies the hand to the surveys and returns a combined document. An override targets only survey items. If the item disappears, the override stays inactive even when the hand contains the same id. Only matching overrides retire from the hand. Save the hand with `write` after accepting the result.

`edit` takes one operation object. Save the old document for undo. A refusal leaves it intact. `add` takes `list` and `value`, with `on` and optional `before` for points. `remove`, `move` (new `at`), `set` (changed fields in `set`) and `reverse` name the item in `on`. `split` takes the point in `at` and the new way's `id`. It keeps the interpolated widths at the cut and records directions where splitting would change an inferred tangent. It reassigns attachments and rows by distance, dividing a crossing stretch. `join` takes the other way in `with`. The two ends must coincide and have the same kind. For survey changes pass the surveys, name a point by way.point, and use `keep` or `take` with `field` to settle a difference. Take without a field removes the entire edit.

### Road window commands

Use editor commands through the palette, CLI or MCP. Pass a project-relative hand file in `file` to `roads.open` or `roads.edit`. Edit takes `create=true` to make an empty network or an `edit` object for the operation. C# `Roads.Edit(network, edit, surveys)` takes JSON strings and returns the hand and combined network in the service response. Pass `op` equal to `move-junction` with `on` and `at` to move a node and its coincident ends, or `take-junction` with `on` to restore them. For `done`, pass the row's `on` and its `id`, `pair` for a disputed corner or `pairs` for a group of filled corners. The hand file records each finished pair in `corrected`. A row without an id or any pair is refused. Disagreement ids include the evidence so a changed conflict appears again. A survey check keeps its distance from the start of the source line. The editor follows the joined pieces of that source record and subtracts the preceding kerb lengths to place the check on its own piece.

`roads.photograph` takes the picture in `file`, its `corners` array, `strength` from zero to one and `show`. Leave out the file to change visibility or strength alone. `roads.top` toggles the plan, `roads.next` takes an optional row index and `roads.done` applies the current row through `roads.edit`.

Choose a tool, snap, kind or cut display with `roads.tool`. The `batch` operation applies up to 16 ordinary edits in `steps` as one change. It rejects nested batches. A refusal keeps the original file. During a drag the overlay follows the pointer while a background job rebuilds the lines and strip meshes. The session keeps one job in flight and uses the newest pointer position when that job ends. The job reads a snapshot and cannot write the file. Leaving the map cancels unfinished clicks. A change of world discards the old terrain samples, including any result still on its way.

### Foot edits and answers

The tool names are `thing` and `row`. Use `roads.edit` or `Roads.Edit` with the following operations. The first places a whole row. The second changes just its third foot. The two numbers in `offset` are left and forward metres in the frame of the row at that place. Pairs count left then right, starting at zero. An omitted number stays reserved. Use `set` on the change id to change it again or `remove` on that id to restore the row values.

```json
{"op":"add","list":"things","value":{"id":"feet","row":{"on":"track","from":"p1+20","every":33.333,"pair":2},"shape":{"round":0.5}}}
{"op":"add","list":"things","value":{"id":"third","part":"feet/2","offset":[0.25,2],"lift":1.5,"needs":{"answer":"round"}}}
{"op":"add","list":"things","value":{"id":"absent","part":"feet/3","omit":true}}
```

The command `roads.object` takes the active scene's local `id`, optional world `at` as [x,z], and an optional `field` and `value` for `tag`, `clear`, `lane` or `answer`. Use component enum spellings such as `StepBack`. A drop edits position and component together. The shape, turn and building choice of a tag are file edits. For an empty tag the lookup key is `object` followed by the stable id. The active scene contributes snapshots only to the window. Mesh reads and the street build run on a worker. The file, CLI and C# services have no active scene.

Pass `StreetReview` after the level to `build_street` for the placed feet, chosen answers and contacts. `Roads.Street`, `network street` and MCP `cli.network` give `feet` with the id, position, height, request and result, and `contacts` with the foot id, way, metre, answer and `inLane`. Contacts name each affected arm even when one foot meets several roads. They are measured before the edges move. A foot leaves the lane free at a parking bay only when its whole outline fits between the sides and ends of the bay. A named lane check is informational. A refusal to fit also appears under problems. The editor publishes checks with the corresponding surface. Its gizmo uses `Thing::outline(gap)`, the local outline in the surface raster, for the foot, its clearance and the lane beyond it.

### Model edges, crossings and group edits

Model rows have 2 to 1000 points with a height and an optional strip on each. Strip names are `road`, `passage`, `lane`, `parking`, `cycle`, `kerb top`, `kerb face`, `pavement`, `island` and `wall`. The default strip is road. The run is 0.5 to 200 m and defaults to 16. The optional lookup passed to `check` tests the object and edge names without loading a scene. A missing edge is a warning. Reversing the way reverses the row and shifts each strip to the correct end of its segment.

A crossing takes 2 to 1000 positions at least 0.1 m apart, width 0.5 to 50 m (default 4), kerb 0 to 0.30 m (default 0.025), run 0.05 to 20 m (default 1) and a boolean cut (default true). For omitted values the check and the street both use the nearest way at the midpoint between the crossing ends, with the settings of the stretches there. A drive takes its own defaults at the start of its stretch. Empty crossing lists are omitted to preserve the original version 1 bytes. A stretch kerb takes a side and an optional height, 0 to 0.30 m, with a run of 0.05 to 100 m (default 1). The file check clips the offset curve of that side to the crossing rectangles, subdividing curved pieces to a chord error of 0.25 mm. It reports a pair once even at a shared segment end. The check bounds subdivision and segment comparisons to ten million steps and the reports to 65536 a file.

A thing's local line encloses an area with 3 to 2000 points within 200 m on each axis. `group` belongs to the file. A single `edit` with `{"op":"move","group":"g","by":[1,2]}` translates all its placed feet. Use `{"op":"set","group":"g","set":{"needs":{"clear":0.5}}}` to set clearance without losing different answers. Group changes accept `turn`, `shape` and `needs`. Use `on` with the foot's id instead of `group` to change one member. Each changed survey foot keeps its own `was`. Reimport compares each member independently. Any refusal leaves the whole group unchanged. The suite `roads.features` covers the file fields, overlap reports and a group of 60 feet.

### Line queries

`build_lines` resolves node and way ends in dependency order. A loop gives a problem. `rebuild` removes absent ways, updates one way and returns its affected descendants in order. `Line::build` takes a resolved way, kind, ground function and problem list. Each interval uses equal tangent distances for a pair of circular arcs. A rise below 0.001 m over the chord becomes straight. `Line::at` clamps to the ends, chooses the outgoing piece at a joint and searches the pieces and marks without allocating. All distances use the horizontal line. Positive curvature and offset turn towards (dz,-dx). Heights blend adjacent ground grades linearly and use Hermite corrections at fixed heights. Ground sampling happens during construction. A missing ground callback is an error at a point without a fixed height.

`place` and `metres` convert between distance and an anchor with signed offset. `nearest` tests the radial or straight projection and both ends of each piece. `parallel` scales each length by one minus offset times bend and divides the bend by the same factor. A fold is refused. `points` bounds chord error by the circular sagitta and refuses more than a million segments.

`roads.document` prints the read time, retained bytes and byte hash for 500 ways with 10000 points. `roads.read`, `roads.write` and `roads.build` are profiler zones. `roads.broken`, `roads.survey`, `roads.edits`, `roads.line`, `roads.tools` and `fuzz.roads` exercise the file limits, reconciliation, changes, curves, merge behaviour and the two command paths. The headless scene probe is `road-line`.

### Survey import and review

`jage/roads/survey.hpp` exposes `import_survey(SurveyInput, SurveyResult, Problems)` over borrowed source texts and optional project kinds, hand and previous base. Supply the scene as `world` for projected inputs. The result holds the checked base and the JSON report. Use `survey_review(base, hand)` for the same ordered list in a window, `survey_table` for the retained table and `survey_credits` for its notices. Import off the frame thread. The terminal and MCP use the same `cli.network` arguments. The command replaces one base below the project after checking it and emits a roads diagnostic.

C# `Jage.RoadSurvey.Import(files, table, world, network, previous)` accepts a dictionary of file names to source texts and optional JSON strings. It returns JSON with `ok`, `problems`, `report` and the base text in `base`. Pass the hand text and base texts to `RoadSurvey.Review` or `RoadSurvey.Credits`. These call the roads service with `op` equal to `import`, `review` or `credits`. Review returns `ok` false and an empty list if reconciliation fails. The in-memory operations write no files. The 8 MiB service limit applies to the whole encoded request, including escaped source text and earlier documents.

The table is under `survey`. A source number and source name give a survey id. A text id uses XXH64 in a separate namespace. The fitter first tests a chord and an endpoint-constrained circle. A shortest path through candidate spans minimises their count and breaks ties by squared residual. It checks the resulting common tangents on the road line itself and splits a failing span at its largest residual. Widths collapse to one value where the tolerance bands overlap. Each way has `kerbs` with side, from and to in metres, source, year and state. A measured interval supplies the arm's fixed half width. Its neighbour cannot move it. Heights are separate from these horizontal measurements.

A node joins the ends of the pieces at each cut. The area holds the participating ends. Its `surveyCorners` preserve each pair and line, including outlines that cannot be represented by a single corner radius. `group` stays on each document thing. A circle maps to `round`, a block to `box`, and a plinth or closed outline to `shape.line`. Local points omit the repeated closing vertex. The file retains the source record, level, one-way flag and lane count on the way. Review and hand edits address ids, independent of file order.

Limits are 256 KiB for the table, 64 sources, 8 MiB per file, 32 MiB of command input, 200000 positions, 65536 features and 65536 vertices per line. The reader bounds the work of fitting, intersecting and projecting. The result has to pass the network reader before replacement. The profiler zone is `roads.import`. The suites `roads.import_lines`, `roads.import_tools`, `roads.import_cost` and `build.notices` cover geometry, the command and service, the 60 km run and packaging. The cost run prints elapsed time, peak resident and retained bytes and a byte digest.

`roads.surveyed_kerbs` takes `engine/roads/tests/surveyed-kerbs.geojson`, a local-metre FeatureCollection of centre lines with widths and 20 junctions with separate `role: corner` lines. The survey is from 2014 under dl-de/zero-2-0. The test compares the width-only estimate and the imported outlines with the measured lines in both directions and reports median and maximum distances per junction. Without the fixture CTest reports a skip.

### Junctions

`build_junction` (`jage/roads/junction.hpp`) takes the arms of an area and returns one `JunctionSurface`. An arm is a row of points with a direction and two half widths, a walk on each side and a height function. Beside the arms it takes things, fields, corner radii and crossings. All results are whole steps of 1/1024 m from a whole metre, on one raster that all areas share. The result holds the triangles sorted by strip, the kerb lines, the border with what lies behind each edge, the rows from which each arm's sweep goes on, the answer to each thing, the bays and the faults.

The work has four steps.

- Outline. Each arm's edges are drawn as bands, things push them (each thing asks for a clear distance and a lane), and all bands are joined with a 2D union. Corners get arcs, narrow gaps close, thin tongues go. Union and difference are the only calls to the polygon library, and their results are brought into one fixed order.
- Heights of the arms. All arms are lifted in one linear system. An arm keeps its own climb, weighted by 4 per step of rank. A fixed height, the row at an open end and a model's edge are given values. Rows of two arms pull on each other while their carriageways touch, less the wider the gap. Where two arms need more than 0.85 of the limit across, they part back to the place where they agree within 5 cm, but not before the last place where their centre lines cross. From there a dividing island of 0.8 m runs between them into the natural corner, with a wall line in it that carries both heights. It also closes every narrow place behind it. Arms that close in on each other twice are measured at both places.
- Triangles. A constrained Delaunay triangulation over whole numbers with exact 128-bit predicates. Outline, kerb, wall and strip lines are fixed edges.
- Heights of the surface. A second system on the triangles keeps each arm's climb and fall and gives way evenly between them. A triangle above the limit is solved again with 4 times the weight, up to 6 rounds. The pavement's tops follow in a third system.

A thing answers with `auto`, `narrow`, `island`, `split`, `step-back`, `round` or `stand`. With `auto`, a house or wall (`"building":true`, off by default) gets `step-back`. In a parking strip the answer is `island`. Elsewhere, within 1.2 m of the edge including the clear distance, two full lanes give `round` and a shortfall of up to 0.8 m gives `narrow`. The rest get `island`. If a round kerb prevents the outlines from joining, the solver tries `narrow`, `island` and `stand` in order. The check names the foot, the way and the answer it used. An explicit choice always wins. An edge that moves out stops before the next thing and at a measured half width, and the sentence about the missing lane names that thing or that width. A thing in a parking strip moves no edge on its side. The walks go on to the front of a thing with a box or a line of its own when less than 1.5 m stays free between them and the thing covers at least 8 square metres: the gap is closed as a narrow place is, and the thing's own ground is taken out again.

A kerb height lies between 0 and 0.30 m and runs back to the arm's own over 1 m. Where two low kerbs meet, the lower one counts. The kerb's face is a strip of its own and has no triangles where the height is 0.

A model's edge is a row of points from left to right, each with a height and the strip that follows. The edge may stand up to 45 degrees askew and its middle at most 2 m from the arm's end. It is refused with a sentence when it is out of reach or turns back on itself.

`check_surface` counts over whole numbers: ground covered twice, gaps, triangles without area, kerbs that cross and open faces. A sound surface has zero in each. `digest` is the same for the same input on every machine and with any number of workers; `roads.junction` pins it over 300 sets.

`roads.junction` builds 300 random sets of 2 to 6 arms from 5 degrees apart with roundabouts, rows of mouths and rows of pillars, on ground of up to 15 percent with arms up to 5 percent off it, and 150 with a town's heights: ground up to 7 percent, arms up to 2 percent off it and up to 0.5 m apart where they meet. `roads.many_junctions` builds 3000 of each in the night. `roads.places` holds the built sets, each about one hard place. `JAGE_ROADS_PICTURES=<folder>` writes a picture of each, `JAGE_ROADS_SLOPES=1` colours it by slope, `JAGE_ROADS_SETS` and `JAGE_ROADS_SET` choose the random sets.

Measured on an Apple M5 Pro with one thread, 3000 sets, mean per set: 1668 vertices, 2998 triangles and 118 KB in 8.4 ms, of which the outline takes 4.8 ms, the triangulation 1.6 ms, the arms' heights 0.5 ms and the surface's heights 1.5 ms. The slowest set takes 30 ms, the built sets 0.3 to 13 ms. With the steep heights 42 places in 3000 sets are steeper than the limit, all named, two of them by more than 15 points. With a town's heights it is 7 places, the worst by 5 points.

The profiler zone is `roads.junction`, the headless scene probe `junction`.

### Barrier meshes and collision

`jage/roads/barrier.hpp` supplies `build_barriers(document, kinds, ground, out, problems, meshes)`. Call it on a worker with the ground below the network. A failure keeps the old output. For a deck use the overload taking a span of `BarrierPoint` at walk height and a kind name. Repeat the first point and height for a closed rim. A stretch's `set.railing` accepts `railing`, `wall`, `guard-rail` or `none`. The latter produces an empty rim.

A way kind's `barrier` object gives defaults. An item's values win. An empty `openings` list clears the kind's openings. On a centre line a metre along a bend counts its arc length. A separate barrier kind uses one strip without a lane. Width and height in metres are 0.4 and 1.2 for wall, 0.12 and 1.1 for fence, 0.16 and 0.8 for guard rail, 0.1 and 1 for railing, 0.7 and 1.4 for hedge. A wall carrying a railing defaults to 0.35 m above the walking surface, a retaining wall to zero. The rail height is above the walk even on a stepped or raised cap. Spacing is 2 m, depth 0.25 m, course 0.2 m and cap 0.08 m.

`BarrierDraw` groups fixed faces by material and 64 m cell. Positions are world metres. Stone uses distance along the run and whole courses measured from world height zero. For sharp corners the wall turns across a short flat end between piers and a hedge follows a rounded end. Hedge shoulders carry two sizes of clusters, selected and turned by a hash of the position. The leaves use the broadleaf sheet `broad_c.png` and the two-sided cutout of `foliage/foliage.shadergraph.json` (chapter 10, "The foliage material"). Part zero is fixed. Part n rotates about the vertical through `gates[n-1].pivot`. The same angles, positive around +y, go to `Barriers::blocks`. A server passes false for meshes and keeps the same collision spans and gate pivots. `blocksFigures`, `blocksShots` and `hides` select the figure, shot and sight tests. Wall sets all three, hedge sets sight alone, fences and rails set figure alone. A gate has its own figure span.

The `roads` service operation `barriers` takes a merged network and optional level `ground` in metres. `Jage.RoadBarriers` keeps the returned collision data for segment queries without allocations. MCP `cli.network` takes `barriers roads/test.network.json` and reports the mesh totals as well as gates. The profiler zone is `roads.barriers`. The command accepts project kinds like `check`.

An outline needs three distinct corners. A rim needs two positions. A width is 0.06 to 5 m, spacing 0.25 to 10 m, depth 0.01 to 5 m, course 0.05 to 1 m, cap 0.01 to 1 m and rail height 0.4 to 3 m. An upper edge lies across from the lower one, within 100 m. There are at most 4096 explicit openings per item, each 0.1 to 100 m wide. Construction bounds the input to 200000 rows per line, ten million crossing steps and 1500000 mesh faces. The suite `roads.barriers` checks welded edges across draws, complete navigation paths on both walks, gates and server masks. The managed test is `services.road_barriers`. Set `JAGE_BARRIER_PICTURES` to an existing folder to write the 1920 by 1080 software views of the triangles. Set `JAGE_ROADS_PICTURES` for `roads.barrier_views` to save a lit daylight lane and the hedge at 2 m and 50 m.

Measurements from one run of `roads.barriers`. The time covers construction on the CPU. Draws count the resulting batches. Retained bytes include mesh buffers and collision data.

| Geometry | Build time | Retained bytes | Triangles | Draws |
| --- | ---: | ---: | ---: | ---: |
| 100 m of hedge | 0.226 ms | 1,503,944 | 8,248 | 7 |
| 5 km of fence and 5 km of hedge | 22.878 ms | 147,911,072 | 890,628 | 237 |

### Street surfaces

For each pair the builder uses the area's explicit `corners` radius first, then a least squares circle fitted to a `measured` line in `surveyCorners` and bounded to 0.4 to 60 m, then the smaller kind radius if the line is missing, filled or within 0.05 m of its chord.

`build_street(document, kinds, ground, problems, level)` in `jage/roads/street.hpp` takes the reconciled network and a height source. Run it on a worker. Supply one connected area per call, within the junction limits of 64 arms, 4096 feet and 4000 m across. A way needs a lane. The street uses the lane widths unless a measured half width is present. The junction receives surveyed fixed sides, model rows, obstacles, strips, priority and the kind's fall. The heights of the crown and the shared points of kerb and walk come from that surface. The other overload takes a junction and its matching surface for a two-way road. It dresses the area inside the cut rows. The caller owns its outgoing sweeps.

Paint has no depth offset. The two sides of a transverse section have to meet the carriageway edge. A junction opens the section where a side goes missing or the rounded outline leaves the arm. The lane marks stop at the last complete section. On a ring the last section joins the first one. Before that a triangle is halved along its edges wherever a straight run between two corners misses the true distance to the kerb by more than 3 hundredths of the gutter's width, so the gutter keeps its width across a crossing and round a corner. The cuts partition each original triangle. An iron rim takes its part first, then border, paint and wear take what remains. A passage takes no stripes. A cover slopes to a recessed centre. A grate sits flat across the gutter with its slots along the kerb. Its longitudinal slope follows the grade between the ends. A narrow stone rim joins it to the gutter. Each inlet reports the centre in world metres. `StreetLevel::strip` keeps the edge and drops the near stone joints, rounding and track detail.

The origin is in whole metres. Each nonempty batch takes one indexed draw. Use `street_mesh` in `jage/roads/street_render.hpp` with a dynamic mesh, bind `street_tile` once per material and pass its texture index to `street_material` for the lit shader. The linear 128 by 128 tiles use a fixed sequence for aggregate, staggered half courses for paving, parallel slots for iron and a complete mip chain. The vertex tint carries paint and the local wear response. The seed mixes the two whole ground coordinates with unsigned integer products. Wear stores driven, turned, stood, age and dirt separately for weather. `mesh_bytes` counts vertex and index arrays before renderer upload, excluding spare capacity, source tags, the shared tiles and the junction solver.

`Jage.Roads.Street(network, surveys)` takes the file texts. The service operation is `street`. The terminal and MCP `cli.network` use `street <file.network.json>`. The result includes `ways`, `ok`, `problems`, `triangles`, `draws`, `meshBytes` and `inlets` with `at` in x, y, z order, `width` and `cover`.

`roads.street` builds the 200 m example by twelve edits, bakes navigation for a chair 0.8 m wide with a 0.03 m climb and prints the near cost over 1 km. `roads.street_sets` uses the 300 town sets of the junction suite. `roads.street_views` renders at 1920 by 1080 and writes PNGs when `JAGE_ROADS_PICTURES` names an existing folder. `roads.street_motion` compares the last sixteen of 200 frames with sixteen subpixel samples per frame, still and walking, using the pan bounds of chapter 15. `roads.street_cost` reports median GPU pass times with 2 km in view for all batches and for stone and paint alone. The target for the latter is 0.5 ms at 1080p.

### Track settings in the network file

Use a strip of type `track` with use `rail`, as in `railway`. A lane with use `rail` alone remains a street for snapping and inspection. An optional `overhead` strip before or after it reserves room for masts on the left or right. Set defaults in the kind's `rail` object and override them in the way's `rail` object. Distances are in metres.

| Field | Default | Range and meaning |
| --- | --- | --- |
| gauge | 1.435 | 0.5 to 3 between the inner faces |
| cant, ease | 0.15, 30 | 0 to 0.3 of height difference, 1 to 500 of transition |
| sleeper, joint | 0.6, 25 | 0.3 to 1.5 between sleepers, 0 to 1000 between joints, zero for welded rail |
| wooden | false | Use timber sleepers on this track. The through line supplies the common sleepers at a switch. |
| suspended, overhead | false, from strips | Hang below one rail, add a contact wire |

On the way alone use `divertFrom`, `divertTo` for the switch at either attachment, `bufferFrom`, `bufferTo` for stops at free ends and `closed` for crossing gates. Each defaults to false. Add `"train":{"cars":6,"speed":80,"stops":[200,520],"dwell":15}` inside `rail` to start a train from this way. Give a whole count from 1 to 65536 and a nonnegative speed in km/h up to 100000000. Optional stops are increasing positive distances travelled in metres up to 100000000. Dwell is 0 to 86400 seconds, default 15.

Give a stretch a `platform` with `side` equal to `left`, `right` or `both`, `distance` from the centre (0.5 to 20, default 1.7) and `height` above the boarding reference (0 to 3, default 0.55). The distance sets the face of a 280 mm edge stone. Its underside projects 90 mm beyond the wall. The warning stripe runs 430 mm from the face. Slab joints appear within 60 m. Reversing exchanges sides and end settings. A split keeps the train on the first piece. Join pieces with matching track settings. A train or buffer on the first piece alone is compatible with a second piece using defaults.

### Railway frames

`build_railway` in `jage/roads/railway.hpp` takes the merged network, kinds and ground on a worker. A network-wide failure returns false and keeps the old output. For a fault on one track it returns true with the usable tracks and names the faulty way in the problems. Its switches are omitted. At an ambiguous shared node the alignments remain visible as separate tracks. The problem names each affected way and the node. Streets retain valid decks and report railway problems as warnings. The Railway card and the railway command show the same sentences as errors. The resulting `Railway` stores tracks in id order. `find` returns the number of tracks for a missing id. Draw each track of a pair as its own way. Snap a branch to the centre of a through way. The end takes the tangent facing its next point unless you set a direction. A split or two aligned ends at a node continue the line.

`RailTrack::at` takes horizontal line metres. Its centre is at running height. Positive offsets go left. The two head centres are at plus and minus half the gauge plus half the head width. On a suspended track there is one head at zero. A bend lifts the outside head by the head spacing times speed squared in metres per second times curvature divided by 9.80665, up to the cant limit.

At a change in curvature, a signed quadratic sideways correction brings the two curvatures to their mean. A cubic taper brings the offset, slope and curvature correction to zero at the outer ends. This keeps the original join and tangent. A smooth step eases the cant. The transition fits in half of each neighbouring arc and at most 0.2 radians on either side. The track levels out at its ends, switches, crossings and platforms. A switch keeps both heads level through the frog and every common bearer. The cant transition starts beyond the last shared bearer. Measure the lead, frog and separation once when preparing the alignments. Rendering and train reservations use the same distances.

Crossings are found in 16 m cells with a tangent intersection refined on both lines. Lines over 0.25 m apart vertically pass separately. Tracks that cross without attachment keep separate routes.

### Train travel

`Railway::route` follows a service from the start of its track and records the selected legs, including any repeated circuit. Keep this route for the whole train when changing switches behind it. Build the route for the next departure with the new switches. A buffer leaves 1.25 m clear. A route or circuit must hold the whole train.

`RailRoute::motion` takes absolute simulation seconds since departure. Use the same start tick, speed and stops on every peer. The distance comes from that time with the dwell periods taken out. This avoids accumulating frame rounding. The result gives travel in metres and current speed in metres per second. `Railway::car` takes a zero-based index from the front and current and previous travel. It returns the body, both bogies, front and rear coupling pins and four axle frames with contact points, wheel angle and joint counts. Each axle uses its own place on the recorded legs. Each bogie faces from its back axle to its front one. Both bogies give the body its direction and roll. The hanging car has its centre 2.6 m below the rail.

The profiler zone is `roads.railway`. The suite `roads.railway` uses `engine/roads/tests/railway.network.json` with a six-car service at 80 km/h, a 150 m bend, bridge and tunnel stretches, a crossing and a separate suspended line.

### Track geometry

Include `jage/roads/rail_mesh.hpp`. Call `rail_meshes` on a worker with the eye position and the distances of the three levels. The map uses 128 m ground cells. A value in `RailView::only` builds that cell alone. Keep a `RailIndex` for the layout and pass its address in `RailView::index`. The index maps cells to 32 m sections. The job skips retained cells before sampling sections and counts the sections in `visits` when supplied. Remove cells beyond `far` and request a replacement on a level change. Keep the train route loaded. Distances use the closest point of the cell so adjacent views agree on the level of a shared cell.

Each nonempty material batch uses one indexed mesh with positions relative to the chunk origin. Use the same `street_mesh` upload as streets. Instance the unit mesh returned by `rail_sleeper` at each sleeper frame in world space with its width as the scale along local x. Full detail includes loose stones, rail seats, fasteners, sleepers and a flat bottom profile. Its height, base, web and head measure 172, 150, 16.5 and 72 mm. A polished 30 mm running band lies between the darker head shoulders. The web and foot have a brown oxide finish. Bolts, pads and profiled sleepers give way to simpler shapes at 12, 21 and 36 m on plain track. The middle level drops the small fittings and uses the running surface and sides. The last level is a ribbon.

Each switch has a common bed and level bearers until the centres separate. The second pair of fastenings appears as each branch rail clears the adjacent seat by 260 mm. Cast bearers are level on gauges more than 50 mm from standard. The distance between tracks determines the blade length and where to cut the rails for the frog. Set `divert` on the switch and call `move_blades` with elapsed seconds. The throw takes 0.8 seconds. Refresh the cells of the switch as it moves. Start a service when the blades are in position. The crossing's `closed` setting supplies the barrier position. Use `rail_signals` with a fraction from zero to one to place a model at each pivot with the matching arm angle and light.

Use `rail_train_mesh` for the neutral coaches, or put your own models at the body and bogie frames. It appends to the supplied chunk. Choose its origin close to the train. Use a fresh chunk for a new frame.

### Drawing a railway

On a client include `jage/roads/rail_render.hpp`. Call `RailMaterials::bind` once with the first of eight free material ids. Keep one `RailDraws` per loaded cell. When a worker delivers its new `RailChunk`, call `RailMaterials::upload` with that cell's draws. The old entities and meshes stay until replacement succeeds. Use `RailDraws::release` on leaving the view. Destroy both shared sleeper meshes when the last cell has gone.

The lit materials use vertex colours and generated surface maps. Ordinary mesh renderers cast and receive shadows. Sleepers share one mesh per material. At normal gauge the cast sleeper is 2.6 m long and up to 0.30 m wide. Its 175 mm middle rises to 214 mm seats between 234 mm shoulders. Timber is level across the top. Seeded stains and pores cover the concrete. Along the timber the seed makes fibres and splits. Sleeper ends vary a few millimetres and some sleepers turn end for end. For your own train models `rail_position` and `rail_rotation` give the translation and rotation for a frame with local z along the way.

`roads.rail_views` draws a switch, a level crossing, a station, a suspended line and timber track. Set `JAGE_ROADS_PICTURES` to an existing folder to keep the 1920 by 1080 PNG files. The cost test compares the median GPU pass times of a 5 km line against the same view with the track hidden.

### Ballast

Prepare `RailSurfaces` on a worker and pass the result to `RailMaterials::bind`. Use `rail_ballast(seed)` for a different quarry. The one metre tile scatters 22 rows of angular stones. Distances to two nearby seeds give the fracture edges. Each stone has a tilted face, tint and roughness. The green channel of the mask holds height. Alpha holds one minus roughness, also packed into the colour map so Simple Lit reads just the colour and normal maps. The normal comes from wrapped height differences. All three images have mip levels down to one pixel.

The crib rises to just below the sleeper tops. Rust and dirt darken the centre. The shoulder varies both in width and depth. Loose fragments thin out from 10 to 19 m and give way to the same surface without extra triangles. In Play the view moves in 8 m steps to keep the nearest fragments around the eye.

### Turnout clearances

The branch and through line each supply one stock rail and one tongue. At a blade the measured gap to the other alignment sets the head width. The foot tapers separately so the thin tip can close against the stock rail. The open tongue travels up to 115 mm. Give the branch enough run to clear the through line by the gauge plus 1.15 m within 500 m. The network check, Railway card and departure all check this clearance before drawing. Move the named branch farther away when it is too short. For a crossover snap its two ends to the two through ways. When the two sets of bearers would overlap, divide them at the branch midpoint projected onto each through way. Shorten the facing sleeper ends where space is tight. The first independent sleeper must clear the common bearers with both ends, including its skew to the through line. The station example has 4.5 m between centres. The station test in `roads.railway` builds four parallel lines with three crossovers and checks that no two triangles have the same corners.

Masts stand every 45 m where the track is clear. A mast that would stand in another track goes to the opposite side. With no room on either side that mast is omitted. Each crossing signal stands on a post extending below running height with the arm pivot on the approach side.

In one offscreen Metal run at 1920 by 1080 the 5 km view had 41 cells, 49 draws and 22014 triangles including sleepers. Median forward pass time over 32 frames after 16 warmup frames was 0.731 ms with the railway and 0.449 ms with the draws hidden, a difference of 0.282 ms. A repeat measured 0.732 ms and 0.353 ms, a difference of 0.379 ms. Before indexing the sections the same view took 49 draws and 21990 triangles with a measured difference of 0.395 ms.

### Level crossings

Pass the same mixed network and ground to `build_street` and `build_railway`. The crossing follows the running height. The street builder cuts the road, paint, kerbs and walks at the outer boards and eases their vertices to that height over 4 m. Concrete panels rest on sleepers 182 mm below the running face. The outer foundations extend 620 mm down. Each approach has a 114 mm diameter signal post, a pair of 200 mm lights with hoods and a gate drive. The two boards outside the rails reach 1.18 m beyond the head centres. The middle board leaves a 64 mm groove inside each head with a floor 40 mm below rail level. A crossing needs enough clear track for the deck on both sides. Draw grade-separated roads more than 0.25 m away in height.

### Reserve a switch

Pass the active routes and their tail travel as `RailRun` entries to `Railway::set_switch`. A route reserves its switches ahead and keeps each one until the tail clears the fork. A repeated circuit retains its switches. `route` refuses a departure over moving blades. For a crossover, divert both switches. The train leaves the second switch facing away from the branch. The movable frog keeps the selected running surface continuous. The railway suite measures both wheel treads against the drawn running faces at the crossing and turnout.

For the frame check run the six cars on the branch and the three cars on the passing loop at 80 km/h without stops. Within 40 m of each turnout compare both contacts of every axle on successive 60 Hz ticks. Estimate the continuous movement by averaging the two track derivatives measured 0.1 mm outside the interval and multiplying by the distance travelled. The measured displacement must differ from this estimate by less than 1 mm in three dimensions. Sampling outside the interval keeps a jump inside it out of the estimate.

### Railway commands and scripts

Run `jage network railway roads/station.network.json 12` to see the trains after 12 simulation seconds. Omit the time to start at zero. MCP `cli.network` takes the same arguments after `network`. Look under `tracks`, `switches`, `crossings` and `trains`. Each train reports its starting way, path, distance travelled, speed in km/h and leading body pose.

In Play use the editor command `roads.control` with `handle` from `Railway.Handle`, `way`, `field`, `seconds` and `on`. The fields are `from`, `to` and `gates`. On means diverted or closed. The reply gives the current blade position from zero to one. A throw takes 0.8 s end to end.

For a file run `jage network railway-control roads/station.network.json controls.json` or pass the same arguments to MCP `cli.network`. Each call prepares one departure, applies the array in order without rebuilding the line, and returns the positions under `controls`. The original file stays unchanged. For example, open the gates and then set the first switch straight after the train passes.

```json
[{"way":"main","field":"gates","seconds":14,"on":false},
 {"way":"loop","field":"from","seconds":28,"on":false}]
```

On an existing C# departure call `CloseCrossings("main", false)` or `SetSwitch("loop", true, false, 28)`. Check the return value and read `ControlReport` on refusal. These operations use the roads service `rail-control`. They preserve train routes and check switch reservations at the given time. Send the same commands in time order on all peers. `RailPlan` still sets the route of a new departure.

To change the network, supply a JSON file of up to 256 edit operations after the time. For example, to select the through line instead of the loop, save this array in `straight.json` and run `jage network railway roads/station.network.json 12 straight.json`. Check `ok` before saving the returned `hand` object as a network. The command leaves the input alone. Use the same add and set operations as `roads.edit` for ways, points, platforms and departures.

```json
[{"op":"set","on":"loop","set":{"rail":{"divertFrom":false,"divertTo":false}}}]
```

In C# pass merged network text to `new RailPlan(text)`. Use `SetTrain(way, cars, speedKmh, stops, dwell)`, `SetSwitch(branch, from, divert)` `SetWoodenSleepers(way, wooden)` and `CloseCrossings(way, closed)`. Save `Network` for the next departure. Call `Dispatch` on a worker and check `Ok` and `Report`. The current departure keeps its recorded route. Use `Railway.Build(text)` directly to run the file's timetable.

If `Ok` is false, read `Report`. A partial result still has `Available` true. It can show the remaining tracks and sample the trains listed under `Trains`. A failed train leaves its track in place. Dispose of partial results too.

Keep the resulting `Railway` while the trains run. Each tick call `Sample(train, car, seconds, previousSeconds, out var pose)` with zero-based indices and times from the same start tick. Speed here is in metres per second. Axles are ordered from the front. `Track` indexes the tracks in the report. Release the departure with `Dispose`; up to 128 can be open at once.

The roads service operation `railway` accepts `seconds`, `ground` and `kinds`, an array of up to 256 distinct project way kinds as JSON objects or file texts. Pass the file texts after the ground level in `Railway.Build(text, 0, kindText)` or `plan.Dispatch(0, kindText)`. The departure retains the kinds for the crossing street in Play. A snapshot with `keep` true retains the prepared departure until `rail-release` with its handle. The managed sample formats numbers directly into a caller buffer and a compact JSON array of handle, train, car and two times. The sample and view read decimal fields with the same portable number reader as the network. Fixed rows let the native and managed sides exchange doubles without building a document each frame. `services.railway` runs the two switches and station in `engine/roads/tests/station.network.json`, including a new departure with the switches straight.

The same suite launches a separate headless `jage_roads_tests rail-replay` process. For both example networks it writes the scalar fields of each native car in order, without structure padding, at ticks 0 to 2700. The managed client builds the network independently and compares every double bit for bit through `Railway.Sample`. It checks contacts on both road crossings, the hanging car height, and the complete read of the temporary stream. This tests the shared simulation and the managed boundary on one host. It does not measure network latency.

### Wheel sound

On a client create a `RailWheelSound` for each car you want to hear. Call `Play()` once and keep the returned voice for gain changes. Each simulation step call `Update(in car)` with a sample taken since the previous step. Dispose of the sound when the car leaves. Give the same time twice when seeking to skip the intervening joints.

The mono generator in chapter 30 reads only the speed and accumulated joint count. Wheel speed controls the rolling level and frequency. Each contact crossing a joint adds a short decaying impact. The count survives between audio blocks. Welded rail with joint spacing zero has only rolling sound.

### Edit a railway in Roads

Choose **Draw** and **Railway**. With road snapping on, click a through track to attach the end of a new branch. Roads snap to other roads and tracks to other tracks. A road crossing the track at running height gets a level crossing.

Use **Move** to select a track. The **Railway** card controls gauge, cant limit, transition, sleeper and joint distances, wire, suspension and gates. At free ends choose a buffer. At attached ends choose whether to divert. A green stroke marks the selected route. The drawing job prepares groups of up to 64 strokes for rails, platforms, switches, decks and sleepers. A repaint skips groups and strokes outside the view. For a platform choose **From** and **To** on the Section card and a side under **Platform**. Set its height and offset. Choose **None** to remove it.

Press **Add train** on the starting track. Set **Cars**, **Speed (km/h)**, **Stops (m)** as a list like `[120,350]` and **Dwell (s)**. Type a time in **Preview (s)** to see every car at that second. The first car uses the selection colour. This control runs `roads.train` with `seconds`. The time belongs to the view. Edits to the timetable go through `roads.edit` and undo with the network.

### Railways in Play

On a client call `railway.Show(ctx.World, eye, seconds)` each frame. Pass the eye in world metres and the same simulation time as for `Sample`. One departure set supplies all trains for that world. The rail-view service belongs to the client renderer. It holds the last delivered view while preparing a replacement. A timetable change on the same layout reuses cells, street and matching car parts. A different switch or gate setting replaces just the cells that contain it. Disposing that departure retires the draws on the next frame. The renderer checks the world identity as well as its address, so a replacement world never retains the old request.

The renderer requests track cells on a background job when the eye moves 8 m in either ground direction. Workers prepare the vertex streams, normals, tangents and sleeper transforms. Only full detail depends on the exact eye. Retain unchanged strip and ribbon cells. At most two changed cells are installed in a frame. Each replaces its old draws after upload. Distant cells retire at the end of the delivery. An intersecting street is built with the first delivery. Use `rail_street` to keep the slotted iron and paved approach materials separate. The exposed approach edges continue 640 mm down to close the gap beside the track bed. Use one connected street area per network for that view. Cars within 5 km along both ground axes share body, bogie, wheel set and coupling meshes for their gauge and suspension. A worker builds these parts in local space. Each tick positions and rotates the instances in world space. A coupling stretches between the adjacent pins. Moving the eye leaves the previous car transforms available for motion vectors. A server needs only the departure and its samples.

The frame test uses two parallel 5 km tracks and two trains of six cars. It measures the railway request and renderer source on the calling thread after loading. It reports microseconds, calls to new and bytes per 60 Hz tick with a fixed eye and following the train. Delivery work counts against the tick that requested it. The wait for a worker is outside the measurement. The figures below come from one pair of runs on the same host. The last row includes two 8 m view changes. These are measurements of the railway part of the frame on the CPU.

| Two six-car trains | Before, us per tick | After, us per tick | Calls to new before | Calls to new after |
| --- | ---: | ---: | ---: | ---: |
| Standing, fixed eye | 970.101 | 7.351 | 212 | 0 |
| 80 km/h, fixed eye | 985.114 | 6.672 | 212 | 0 |
| 80 km/h, following | 1014.115 | 9.287 | 300.083 | 17.367 |

In 60 following ticks the renderer installed five replacement cells instead of 82. The car meshes stayed at the same version throughout.

### Station example

Follow [Lay a railway line](../guides/13-lay-a-railway-line.md) for two switches and a stop. The test is `roads.rail_game`. First build the `jage_rail_render_tests` target for the seeded ground texture. Run `python3 engine/roads/tests/rail_game.py build/macos-clang/cli/jage build/macos-clang/rail-trip` with a new output directory. It creates a 3D project, draws the line from network edits, embeds the checked hand file in a presentation system, runs seven seconds of offscreen Play at twice normal train speed and builds a development player. The test holds the simulation sample at 14 s and waits for `railway.Ready(ctx.World)` before asking for the next screen capture. It exits after saving that frame. The renderer reports unsettled while a delivery or its uploads are pending. The station uses a tiled meadow and the same sun as the turnout. The 1920 by 1080 picture is `station.png` in that directory.
