"""Run an opt-in game through the account, storage and message bindings."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()


def run(*args, fails=False):
    p = subprocess.run([cli, *args], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       env=dict(os.environ, JAGE_BATCH="1", HOME=str(tmp), JAGE_USER_CACHE_DIR=str(tmp / "cache"),
                                JAGE_USER_DATA_DIR=str(tmp / "data"), XDG_DATA_HOME=str(tmp), APPDATA=str(tmp)))
    if (p.returncode != 0) != fails:
        raise RuntimeError(f"{args} returned {p.returncode}\n{p.stdout}")
    return p.stdout


with temp_dir("jage-platform") as tmp:
    project = tmp / "Harbour"
    run("new", "Harbour", "--folder", project, "--template", "game")
    settings = project / "project.json"
    config = json.loads(settings.read_text(encoding="utf-8"))
    assert not config["settings"].get("framework")
    source = project / "source"
    for path in source.glob("*.cs"):
        path.unlink()
    for path in (project / "tests").glob("*.cs"):
        path.unlink()
    (source / "PlatformGame.cs").write_text(Path(__file__).with_name("PlatformGame.cs").read_text(encoding="utf-8"), encoding="utf-8")
    (project / "tests/PlatformTests.cs").write_text("""
using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Threading;
using Jage.Framework;
using Jage.Testing;
[assembly: PlayMode]
public class PlatformTests
{
    [Test]
    public void CheckPlatform() { Expect.Equal("ok", Harbour.Game.Result); }

    [FrameTest]
    public IEnumerator Autosave()
    {
        var storage = PlatformStorage.Current;
        Expect.True(storage.Capabilities.SupportsBackgroundCommits);
        var blob = new byte[6_000_000];
        var changes = new Dictionary<string, byte[]?> { ["blob"] = blob };
        var clock = Stopwatch.StartNew();
        Expect.True(storage.Commit("one", changes) == PlatformResult.Ok);
        double blocking = clock.Elapsed.TotalMilliseconds;
        var samples = new double[8];
        long most = 0;
        for (int i = 0; i < samples.Length; ++i)
        {
            blob[0] = (byte)(i + 1);
            long before = GC.GetAllocatedBytesForCurrentThread();
            clock.Restart();
            var save = storage.CommitAsync("one", changes, automatic: true);
            samples[i] = clock.Elapsed.TotalMilliseconds;
            most = Math.Max(most, GC.GetAllocatedBytesForCurrentThread() - before);
            blob[0] = 0;
            while (!save.IsCompleted && clock.Elapsed.TotalSeconds < 60)
            {
                Thread.Sleep(1);
                yield return null;
            }
            Expect.True(save.IsCompletedSuccessfully && save.Result == PlatformResult.Ok);
            yield return null;
        }
        Array.Sort(samples);
        Console.WriteLine($"autosave 6000000 bytes: blocking={blocking:F3} ms submit including copy median={(samples[3]+samples[4])/2:F3} ms max={samples[7]:F3} ms managed={most} bytes");
        Expect.True(most < blob.Length);
        Expect.True(storage.Read("one", "blob", out var now) == PlatformResult.Ok && now[0] == 8);
        Expect.True(storage.Read("one", "blob", out var old, StorageVersion.Backup) == PlatformResult.Ok && old[0] == 7);
        var info = new Dictionary<string, string> { ["title"] = "Now" };
        byte[] icon = [8, 9];
        var first = storage.CommitAsync("two", new Dictionary<string, byte[]?> { ["a"] = [1], ["b"] = [] }, new(info, icon));
        icon[0] = 0;
        info.Clear();
        var second = storage.CommitAsync("two", new Dictionary<string, byte[]?> { ["a"] = [2], ["b"] = null }, create: false);
        Expect.True(storage.Info("two", out var saved) == PlatformResult.Ok && saved != null && saved.Blobs.Count == 1 &&
            saved.Metadata.Fields["title"] == "Now" && saved.Metadata.Icon[0] == 8);
        Expect.True(first.IsCompletedSuccessfully && second.IsCompletedSuccessfully && first.Result == PlatformResult.Ok && second.Result == PlatformResult.Ok);
        Expect.True(storage.Read("two", "a", out var backup, StorageVersion.Backup) == PlatformResult.Ok && backup[0] == 1);
    }
}
""", encoding="utf-8")
    config["settings"]["framework"] = True
    config["settings"]["player"]["product_name"] = tmp.name
    settings.write_text(json.dumps(config), encoding="utf-8")
    result = run("script", "test", "--project", project)
    print(result)
    assert "tests: 2 passed, 0 failed" in result, result
    script = tmp / "input.json"
    script.write_text(json.dumps([{"frame": 3, "suspend": 30}, {"frame": 6, "session-end": True}]), encoding="utf-8")
    play = ("play", project, "--headless", "--frames", "12", "--fixed-hz", "60", "--fail-on", "error")
    run(*play, "--input", script, "--", "--save-on-exit")
    trace = tmp / "reopened"
    output = run(*play, "--", "--reopen", trace)
    assert trace.exists() and trace.read_text() == "resumed and left", output
    print("autosave: suspension completed before resume, session end and backup reopened")
