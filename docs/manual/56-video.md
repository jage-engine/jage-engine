# 56 - Video playback

## Game guide - Play a movie on a panel or a surface

Use a `VideoPlayer` for an intro, a cutscene or an in-world display. The player supplies one texture to both an Image and a material. Its soundtrack uses the game mixer.

### Prepare a movie

Convert a WebM source before adding it to the project. Except for Linux, a build copies the movie unchanged. With the `movies` folder in place, run

```sh
ffmpeg -i intro.webm -c:v libx264 -pix_fmt yuv420p -bf 2 -r 30 -c:a aac -ar 48000 -ac 2 -movflags +faststart movies/intro.mp4
```

1. Put a 30 fps H.264 and AAC movie in `movies/intro.mp4` under the project folder.
2. Add `movies` to the array `settings.build.loose` in project.json. Use that same relative name in play and in a package.
3. Check the dimensions, rate, duration and audio before connecting the picture.

```sh
jage video probe movies/intro.mp4
jage video play movies/intro.mp4 --headless --seconds 5 --report
```

A Linux client uses an AV1 and Opus MP4 rendition. The build host needs ffmpeg with libaom-av1 and libopus. Set `JAGE_FFMPEG` to its executable or put it on PATH. Probe the packaged movie on Linux. The Linux reader opens that rendition only, so Play in the Linux editor cannot show the project's H.264 source.

### Connect the picture

Add a VideoPlayer component to an entity in the inspector and set its file, or start it from C# with `Jage.Video.Movies`. Keep the Image and material, then bind each new picture handle once. The pixels change in place.

```csharp
Movies.Play(world, entity, "movies/intro.mp4");
```

In the frame update, use the same picture for both consumers.

```csharp
var picture = Movies.Picture(world, entity);
if (picture != null && image.Texture != picture)
{
    image.Texture = picture;
    material.SetTexture("_BaseMap", picture);
}
```

| Action | Call or field |
|---|---|
| Play repeatedly | Pass `loop: true` to `Movies.Play` |
| Jump to a time | `Movies.Seek(world, entity, 2.5f)`, clamped to the movie |
| Skip | `Movies.Stop(world, entity)` |
| Time subtitles | Read `seconds` on the component |
| Leave a cutscene | Check `finished` and handle `failed` separately |
| Mix sound | Set `bus` and `volume` on the component |

## Engine reference

`engine/video` exposes `jage::video::Player` in `jage/video/video.hpp` and the component and `Presentation` in `jage/video/presentation.hpp`. The client host updates the presented world before laying out its UI, in the player and in the editor's Play alike (`player::GameFrame::services`, chapter 26). In the editor the films play while the Game view has a host: its Pause holds them, Step moves them by the step's time, and Stop ends them (test `editor.play_frame`). Disabling the component, changing the world or clearing `playing` releases the voice, decoder and texture. The final image stays until stop or replay. Set the alias to name an additional render target in a material. Without an alias the output is a runtime RGBA8 texture. The player owns both handles.

The worker opens the tracks, prepares the sound as a mixer clip and queues two to eight pictures. It restarts the decoder before a looping voice wraps. A loop counts its passes with the voice, at volume 0 too, where the voice holds no mixer voice.

Each seek discards queued pictures, decodes forward from a sync point and starts the voice at the requested time. The time is clamped to the track: a seek to the end or past it finishes the movie, and starts a looping one over. The sound may outlast the pictures. A seek into that part plays the rest of the sound under the last picture, then the movie finishes or begins its next pass. `Player::seek` answers false only without a track or for a value that is not finite.

`Player::stop` joins the worker. Its flag reaches the decoder through `Decoder::watch`, and every loop and wait inside `open`, `seek` and `read` asks `stopped()` per packet or buffer, as the copy of a packaged movie and the conversion of its sound do per part. So a stop waits for one call of the system at most, never for the rest of a long sound track. A decoder registered from outside follows the same rule.

A picture is due within half a frame of the audible sample time. Superseded pictures count as drops. With no soundtrack or mixer the host supplies elapsed seconds. The profiler records `video.decode`, `video.upload`, `video.queue`, `video.offset_us` and `video.dropped`.

The input contract is a local movie of up to 600 seconds, 1 to 240 fps, dimensions up to 4096 on each axis, mono or stereo sound. Sound is prepared in memory before playback. AVFoundation supplies Apple frames, Media Foundation supplies Windows frames, and MediaCodec supplies Android frames through a YUV image reader. The Linux reader accepts the build's non-fragmented MP4 with one media extent, no composition offsets, 8 bit 4:2:0 AV1 and optional stereo Opus. It checks chunk offsets, lengths, run counts and time scales before handing packets to dav1d and Opus.

Sound keeps its own start. Every decoder lays the samples at their track time, with silence before a sound that begins after the first picture. On Android the first packet's time gives the start, since a codec that trims its priming stamps its first samples late. On Windows, Media Foundation timestamps decoded sound from the first packet. The MP4 reader converts the leading empty edit from the movie time scale and the media start from the sound track time scale. It trims AAC priming before placing each packet after the leading silence and clips the last packet to the edit. Without a sound edit list Windows keeps the AAC priming samples.

On Windows the player subtracts the picture track's media start and adds its leading gap. This removes the two frames of delay in the example above. A seek makes the inverse conversion. Most versions of Media Foundation ignore an edit list and some apply it, so it never sees one: it reads the file through a stream that names each list free space, and the packet times are the file's own on every version. Windows warns about an unsupported edit list and uses packet times for that track.

The Linux reader takes the start from the edit list, which may hold one empty edit and then the track at normal speed. It refuses any other edit list.

Android and Linux convert limited range Y'CbCr themselves (`engine/video/src/track.hpp`) with the matrix the track names. A track that names none is BT.709 from 720 lines on and BT.601 below.

Media Foundation is an optional part of Windows, missing on some editions until their Media Feature Pack is installed. The decoder loads `mfplat.dll` and `mfreadwrite.dll` from the system folder at the first movie. Without them that movie fails with a message that names the pack, and the game runs on. `build.windows_player` and `build.windows_runtime` fail on an image that imports a Media Foundation library (chapter 28).

`jage video` and MCP `cli.video` accept `probe <file>`, `verify <file>` or `play <file> [--headless] [--seconds S] [--seek S] [--loop] [--report]`. Play measures presentation without opening a window. Headless selects the null mixer device. Loop needs a duration. The report gives displayed and dropped frames, the 95th percentile of the absolute difference between presentation timestamps and the voice clock, seek and loop timing, and peak CPU time spent updating the player on the caller's thread. This excludes GPU drawing and physical display latency.

The fixtures in `engine/video/tests` encode the frame number in sixteen black or white blocks and a tone at each second. The 60 second fixture is 1920 by 1080 at 30 fps. The short fixture, one whose sound starts at 0.5 s and outlasts its second of pictures, and their Linux renditions drive `video.playback`. `services.video` compares the Image and material against shared references. `fuzz.video_mp4` replays the Linux fixture through the sample reader.

## Measuring synchronisation

Run `jage video verify engine/video/tests/60.mp4` on an Apple or Windows host. For Linux pass the built AV1 rendition of this fixture. The command uses a real-time null output.

Two tests cover the fixture on unsanitized Apple, Android and Windows hosts.

`video.numbered_minute` steps the offline device, so no clock of the machine enters it: 1803 pictures in order through the loop, none dropped, each within one picture of the mixer's time, and the landing of a seek.

`video.synchronisation` measures the last 15 seconds in real time. It runs alone in ctest and is one of the `MEASURED` tests of the push gate (chapter 01). It judges the seek by the worker's own work, at most 30 pictures decoded and 250 ms of its CPU time, because the wall time of a seek on a loaded machine is the load's. The figures print both.

For a device run, copy the same fixture to the root of a development project as `60.mp4`, list it in `settings.build.loose` and launch the development player with `--video-probe`. The probe uses the native device and fails if only null output opens. Read the video diagnostic and the process result. A release player ignores the probe during startup.

Each measured frame is identified by its decoded pixels. The probe counts output samples from the first tone at the master tap, checks the offset at the 95th percentile and measures the time between the last picture and the first picture of the next cycle. It seeks to frame 915 at 30.5 seconds and times the landing. The limits are 40 ms p95, 18 drops out of 1800, one frame at the seam, 250 ms to seek and 1 ms peak caller CPU per update. The tap measures the mixer output before physical speaker and display latency.
