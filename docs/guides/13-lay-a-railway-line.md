---
title: Lay a railway line
summary: Build a passing loop with two switches, stop a train beside a platform and run it in Play.
category: user-guide
level: beginner
minutes: 10
---

# Lay a railway line

Start on level ground in an open project. You will make a through line and a loop beside a station. The example uses a three-car train. You need 60 m of track to hold it before it moves.

## Step 1: Draw the through line

1. Open **Window > Roads**. Enter `roads/station.network.json` and choose **New**. Use another name if it exists.
2. Choose **Railway** under **Kinds**, then **Draw**. Click the start of the track and a point 600 m east of it. Right-click to finish.
3. Choose **Move**, click the track and find **Railway** in the Inspector. Keep **Gauge** at 1.435 m. Turn on **End buffer**. Leave **Wooden sleepers** off for concrete, or turn it on for timber. Choose **Contact wire** for masts and a wire.
4. To add a level crossing choose **Lane** and draw across the line about 70 m from its start. Select the track again to operate **Gates down**. Check the road in Play for the boards and the gaps inside the running faces.

## Step 2: Make the loop

1. Choose **Railway** and **Draw** again. Use **Snap** to choose roads. Start on the through track 100 m from its beginning.
2. Click about 80 m farther east and 4.5 m north. Continue east for 180 m. Finish on the through track 440 m from its start. You now have a switch at each end.
3. Choose **Move** and select the loop. Turn on **Divert at start** and **Divert at end**. Look for the green strokes following the loop. To run straight through, turn both off.
4. Under **Section**, choose the two inner points as **From** and **To**. Under **Platform** choose **Left**. Use a height of 0.55 m and offset of 1.7 m. The green edge follows the track when you move a point.

## Step 3: Stop at the station

Select the through line and press **Add train**. Set **Cars** to 3, **Speed** to 72, **Stops** to `[250]` and **Dwell** to 5. Confirm each entry. A stop measures how far the rear of the train has travelled from departure.

Type 9 in **Preview (s)**. The front car should be on the loop. At 14 seconds the train stands beside the platform. At 28 seconds the front has returned to the through line and is travelling east.

Run `jage network railway roads/station.network.json 14` from the project folder. Look for two switches, a path of three legs and a speed of zero. If a track fails, find its name on the Railway card or in `problems`. Fix the named way in Roads. The street and other tracks remain in the document. If a switch is missing, check that the end snapped to the centre line. If the route is too short, extend the through track beyond the station or use fewer cars.

## Step 4: Run in Play

For a project with a single hand file, copy its saved text to `assets/data/station.json` and run `jage assets scan --project .`. For a network with surveys use the combined `network` object from `jage network show`. Keep the authoring file in Roads. For project kinds pass their way kind JSON texts after the ground height, for example `Railway.Build(text, 0, wiredKind)`.

Register a presentation system with `game.Add(new Station());` in your game's `Setup`. Add this class to a file in `source/`. Put the camera beside the station facing the track. Replace the eye position below with the camera position in your scene.

```csharp
using Jage;

public sealed class Station : ISystem
{
    private Railway? line;
    private RailWheelSound? wheels;
    private double previous;

    public void Declare(SystemBuilder b) => b.Name("Station").Group(SystemGroup.Presentation);

    public void OnCreate(World world)
    {
        string? text = Assets.Text(Assets.FindPath("data/station.json"));
        if (text == null) { Log.Error("Station", "Scan the station asset."); return; }
        line = Railway.Build(text);
        if (!line.Ok) Log.Error("Station", line.Report);
        if (!line.Available) return;
        wheels = new RailWheelSound();
        wheels.Play();
    }

    public void OnUpdate(ref SystemContext ctx)
    {
        if (line == null || !line.Available) return;
        double seconds = ctx.ElapsedTime;
        line.Show(ctx.World, new Vec3d(236, 7, 9), seconds);
        if (line.Sample(0, 0, seconds, previous, out var car)) wheels?.Update(in car);
        previous = seconds;
    }

    public void OnDestroy()
    {
        wheels?.Dispose();
        line?.Dispose();
    }
}
```

Use `line.CloseCrossings("main", false)` to open the gates after the train passes. Once the rear has cleared the first switch, `line.SetSwitch("loop", true, false, seconds)` sets that switch straight. Read `line.ControlReport` if it returns false. Use the actual way ids from your file. The editor command `roads.control` takes the same settings together with `line.Handle`. For a sequence in the terminal use `jage network railway-control`, described in the [command reference](../api/cli.md).

Press **Play**. Look for the bogies turning before the body, listen for a joint every 25 m and watch the train leave after its five-second wait. For network play, take the elapsed time from the shared simulation tick. For a large network prepare the departure on a worker before showing it.

To hang a train from a single rail, draw a separate line and set **Suspended**. Give the points enough height for the underside of each car and everything that passes below. Add your own supports as models and place their feet with **Pillar Row**.

See [Draw and shape roads](../manual/60-roads.md#draw-and-shape-roads) for more ways to move points and [Your first game](../manual/39-first-game.md#build-the-app) for a local build.
