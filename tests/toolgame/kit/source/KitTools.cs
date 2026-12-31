using System;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using Jage;

namespace Kit
{
    // What a game gives the package's export.
    public interface ILineSource
    {
        string[] Lines();
    }

    public static class KitTools
    {
        // finds the game's ILineSource and writes its lines to out/lines.csv; the first argument is the exit code
        [Tool("Kit/Export lines", Description = "writes the game's lines to out/lines.csv")]
        [RequiresUnreferencedCode("finds the game's ILineSource by reflection")]
        public static int ExportLines(string[] args)
        {
            ILineSource? source = null;
            foreach (Type t in ToolRun.GameAssembly!.GetTypes())
                if (typeof(ILineSource).IsAssignableFrom(t) && !t.IsInterface && !t.IsAbstract) source = (ILineSource)Activator.CreateInstance(t)!;
            if (source == null) throw new InvalidOperationException("the game has no ILineSource");
            string[] lines = source.Lines();
            string folder = Path.Combine(Application.DataPath, "out");
            Directory.CreateDirectory(folder);
            File.WriteAllText(Path.Combine(folder, "lines.csv"), "line\n" + string.Join("\n", lines) + "\n");
            Console.WriteLine("exported " + lines.Length + " lines for " + ToolRun.Name);
            return args.Length > 0 ? int.Parse(args[0], System.Globalization.CultureInfo.InvariantCulture) : 0;
        }
    }
}
