---
title: Draw a road with a junction, a bridge and a tunnel
summary: Trace a route in plan, connect a side road and change the height and structure of individual stretches.
category: user-guide
level: beginner
minutes: 5
---

# Draw a road with a junction, a bridge and a tunnel

Start in an open project. If you have a world with hills and a valley, open it first. You can practise on level ground too. You will make a network file in the project. Its plan shows where the roads go. The height profile shows how they climb.

## Step 1: Draw the main road

1. Choose **Window > Roads**. Enter `roads/hill.network.json` in the file box and choose **New**. If the file exists, choose another name.
2. Under **Kinds** choose **Mountain Road**. Click five times from left to right across the middle of the plan. Leave about the same space between points. Aim for two points on opposite sides of a dip and two more on either side of a hill. Right-click to end the line.
3. Choose **Move**, then click the middle point. In **Height Profile**, drag the point up. The bright line is the road and the thin line is the ground. The coloured areas show where the ground would be cut or filled. Choose **Cut and Fill** to see those places in plan.

## Step 2: Choose a bridge and a tunnel

1. In the Inspector find **Section**. The lists **From** and **To** follow the order you clicked. Leave From at the first point and set To to the second point. Under **Bridge and Tunnel** choose **Bridge**. Look for its band above the profile.
2. Set To to the last point, then From to the fourth point. Choose **Tunnel**. The span now has a tunnel band of its own. This is the stretch that runs inside the hill.
3. Choose a stretch under **In This Network** to change it. Press its lit button to remove your choice. A blue dot beside a number sets it back to the kind's value.

## Step 3: Add a side road

Choose **Lane** under Kinds. Check that the Snap button says **Roads**. If it says something else, click it until Roads appears. Click below the middle of the main road, then click on its centre line. The new road ends there. Select the main road to see the junction in its height profile.

If you missed, choose **Join** and drag the free end onto the main road. To make one part wider, choose **Widen** and drag an edge beside a point. Use Undo if you pulled the wrong edge.

Each change saves the network. **Top View** brings back your previous scene view. Open the same file in Roads to keep working on it.

## Step 4: Leave room for a pillar

1. Draw a Town Street. Choose **Thing**, click near its edge and select the foot with **Move**. In the Inspector set the radius to 0.5 m, **Road clearance (m)** to 0.25 and **Lane width (m)** to 2.75.
2. Under **How the road reacts**, keep **By itself** selected. Drag the pillar from the kerb to the middle. Read the label beside the pillar to see how the street changes. A warning triangle means you should look in **Checks**. For a house corner choose **Block** and turn on **House or wall**. Click a line in **Checks** to see where a foot meets a lane.
3. Draw a Railway along the street. Choose **Pillar Row**, pick the railway, set Start to 20 m, Distance to 33.333 m and Pair to 2 m. Choose **Place row**. Click one foot and choose **This foot**. Drag it aside, then move the railway. Check that the foot keeps its extra distance.
4. To use a tree from the scene, drag it from Hierarchy to the plan. Set **Road clearance (m)** under **Road settings**. With a prefab, look for **own** next to the value you changed.

## When a survey misses a corner

Open the hand file that names the survey. Under **Photograph** enter the project path of a north-up picture and its outer corners in world metres. For a picture covering 100 m east and 80 m south from the origin, enter `0,0,100,80`. Choose **Place**. Adjust **Strength** until you can see both the lines and the kerbs.

Choose **Next** in Checks. The distance in a check is measured along the street from its start. If a corner leaves too little pavement, compare the two widths and move the corner or the road until there is room to walk. Broken lines mark estimates. Solid lines mark measurements. Drag the large point at the junction to line up the roads with the picture. The survey stays visible. To reverse a correction choose **Go back to the survey**. Without a picture, use the grid to measure distances in metres. To check a bend, click the radius field beside the two street names. The map highlights that corner. Choose **Done** when the corner is right.
