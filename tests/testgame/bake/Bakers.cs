// source: own, manual 28 "Bake steps in C#"
using System;
using System.Buffers.Binary;
using System.IO;
using Jage.Editor;

[EditorExtension("Other tool")]
public sealed class OtherTool : EditorExtension
{
    public override void Start(EditorContext context) => File.WriteAllText(Path.Combine(context.ProjectFolder, "started"), "yes");
}

public static class Bakers
{
    [BakeStep("garden.count", Inputs = new[] { "plants.txt" }, Outputs = new[] { "counts.bin" })]
    public static void Count(BakeContext context)
    {
        byte[] plants = context.Read("plants.txt");
        Span<byte> bytes = stackalloc byte[4];
        BinaryPrimitives.WriteInt32LittleEndian(bytes, plants.Length);
        context.Write("counts.bin", bytes);
    }

    [BakeStep("garden.seed", Inputs = new[] { "z.txt", "a.txt" }, Outputs = new[] { "fruit/seed.bin", "empty" })]
    public static void Seed(BakeContext context)
    {
        if (context.UtcNow != DateTime.UnixEpoch || context.Inputs[0] != "a.txt") throw new InvalidOperationException();
        Span<byte> bytes = stackalloc byte[5];
        BinaryPrimitives.WriteUInt32LittleEndian(bytes, context.Random.NextState());
        bytes[4] = context.Read(context.Inputs[0])[0];
        context.Write("fruit/seed.bin", bytes);
        context.Write("empty", Array.Empty<byte>());
    }

    private static System.Collections.Generic.IEnumerable<long> Times()
    {
        yield return DateTime.UtcNow.Ticks;
    }

    [BakeStep("garden.iterator", Outputs = new[] { "clock" })]
    public static void Iterator(BakeContext context)
    {
        foreach (long time in Times()) context.Write("clock", BitConverter.GetBytes(time));
    }

#pragma warning disable JAGE0026
    private static async System.Threading.Tasks.Task<long> TimeAsync()
    {
        await System.Threading.Tasks.Task.CompletedTask;
        return DateTime.UtcNow.Ticks;
    }
#pragma warning restore JAGE0026

    [BakeStep("garden.async", Outputs = new[] { "clock" })]
    public static void Async(BakeContext context) => context.Write("clock", BitConverter.GetBytes(TimeAsync().Result));

    private interface IClock { long Time(); }
    private sealed class Wall : IClock { public long Time() => DateTime.UtcNow.Ticks; }

    [BakeStep("garden.virtual", Outputs = new[] { "clock" })]
    public static void Virtual(BakeContext context)
    {
        IClock clock = new Wall();
        context.Write("clock", BitConverter.GetBytes(clock.Time()));
    }

    [BakeStep("garden.null", Inputs = null!, Outputs = new[] { "clock" })]
    public static void Null(BakeContext context) { }

    [BakeStep("garden.clock", Outputs = new[] { "clock" })]
    public static void Clock(BakeContext context) => context.Write("clock", BitConverter.GetBytes(TimeOfDay()));
    private static long TimeOfDay() => DateTime.UtcNow.Date.Ticks;

    [BakeStep("garden.disk", Outputs = new[] { "disk" })]
    public static void Disk(BakeContext context) => context.Write("disk", File.ReadAllBytes("private.txt"));

    [BakeStep("garden.read", Outputs = new[] { "file" })]
    public static void Read(BakeContext context)
    {
        try { context.Read("hidden.txt"); }
        catch (InvalidOperationException) { }
        context.Write("file", Array.Empty<byte>());
    }

    [BakeStep("garden.wrong", Outputs = new[] { "right" })]
    public static void Wrong(BakeContext context) => context.Write("wrong", Array.Empty<byte>());

    [BakeStep("garden.missing", Outputs = new[] { "one", "two" })]
    public static void Missing(BakeContext context) => context.Write("one", Array.Empty<byte>());

    [BakeStep("garden.fail", Outputs = new[] { "one", "two" })]
    public static void Fail(BakeContext context)
    {
        context.Write("one", new byte[] { 1 });
        throw new InvalidOperationException("The garden needs water");
    }

    [BakeStep("garden.slow", Outputs = new[] { "slow" })]
    public static void Slow(BakeContext context)
    {
        Console.Write("begin-output" + new string('x', 65536) + "end-output");
        Console.Out.Flush();
        System.Threading.Thread.Sleep(1800);
        context.Write("slow", Array.Empty<byte>());
    }

    [BakeStep("garden.cancel", Outputs = new[] { "one", "two" })]
    public static void Cancel(BakeContext context)
    {
        context.Write("one", new byte[] { 1 });
        System.Threading.Thread.Sleep(30000);
        context.Write("two", new byte[] { 2 });
    }

    [BakeStep("garden.unstable", Outputs = new[] { "hash.bin" })]
    public static void Unstable(BakeContext context) => context.Write("hash.bin", BitConverter.GetBytes("sample".GetHashCode()));

    [BakeStep("garden.escape", Outputs = new[] { "../outside" })]
    public static void Escape(BakeContext context) { }

    [BakeStep("garden.conflict", Outputs = new[] { "Counts.bin" })]
    public static void Conflict(BakeContext context) => context.Write("Counts.bin", Array.Empty<byte>());
}
