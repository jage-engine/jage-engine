using System;
using System.IO;
using Jage;

namespace ToolGame
{
    public sealed class GameLines : Kit.ILineSource
    {
        public string[] Lines() => File.ReadAllLines(Path.Combine(Application.DataPath, "content", "lines.txt"));
    }

    public sealed class GameTools
    {
        // the project's paths and its asset database without a world
        [Tool("ToolGame/Write report")]
        public static void WriteReport()
        {
            string notes = Assets.Text(Assets.FindPath("notes.txt")) ?? "no asset";
            string folder = Path.Combine(ToolRun.ProjectPath, "out");
            Directory.CreateDirectory(folder);
            File.WriteAllText(Path.Combine(folder, "report.txt"), "project " + Path.GetFileName(Application.DataPath) + "\n" + notes);
            Console.WriteLine("report written");
        }

        [Tool("ToolGame/Throws")]
        public static void Throws() => throw new InvalidOperationException("the report has no lines");

        // each argument in brackets, so an empty one shows
        [Tool("ToolGame/Echo arguments")]
        public static void EchoArguments(string[] args)
        {
            foreach (string a in args) Console.Write("[" + a + "]");
            Console.WriteLine();
        }

        [Tool("ToolGame/Needs a world")]
        public static int NeedsAWorld() => (int)World.Default.EntityCount;

        // listed as a problem: a tool method is static
        [Tool("ToolGame/Not static")]
        public void NotStatic() { }
    }
}
