// source: own, manual 28 "Bake steps in C#"
using System;
using System.Collections.Generic;
using System.IO;

namespace Jage.Editor
{
    /// <summary>A build command on a static void method taking BakeContext. List its name in settings.build.bake_steps.</summary>
    [AttributeUsage(AttributeTargets.Method, Inherited = false)]
    public sealed class BakeStepAttribute : Attribute
    {
        /// <summary>Give the step a project name such as garden.count.</summary>
        public BakeStepAttribute(string name) => Name = name;

        /// <summary>The name in project.json and the build report.</summary>
        public string Name { get; }

        /// <summary>Files below the project root, with forward slashes.</summary>
        public string[] Inputs { get; set; } = Array.Empty<string>();

        /// <summary>Files to write below baked/ in the game's loose data. Declare at least one.</summary>
        public string[] Outputs { get; set; } = Array.Empty<string>();
    }

    /// <summary>The input snapshot and pending outputs of one build command. Use Read and Write for all file access.</summary>
    public sealed class BakeContext
    {
        private readonly string[] _inputs, _outputs;
        private readonly Dictionary<string, byte[]> _pending = new(StringComparer.Ordinal);
        private readonly string _folder;
        private string? _error;

        internal BakeContext(BakeStepAttribute step, string folder)
        {
            _folder = folder;
            _inputs = step.Inputs;
            _outputs = step.Outputs;
            Array.Sort(_inputs, StringComparer.Ordinal);
            Array.Sort(_outputs, StringComparer.Ordinal);
        }

        /// <summary>The step's input names in ordinal order.</summary>
        public IReadOnlyList<string> Inputs => Array.AsReadOnly(_inputs);

        /// <summary>The step's output names in ordinal order.</summary>
        public IReadOnlyList<string> Outputs => Array.AsReadOnly(_outputs);

        /// <summary>The build clock always reads 1 January 1970, midnight UTC.</summary>
        public DateTime UtcNow => DateTime.UnixEpoch;

        /// <summary>A fresh engine random stream for each step, seeded with 1.</summary>
        public Rng Random = new(1);

        private InvalidOperationException Refuse(string reason) => new(_error ??= reason);

        /// <summary>Read a fresh copy of the named input as it was when the build took its snapshot.</summary>
        public byte[] Read(string path)
        {
            int index = Array.IndexOf(_inputs, path);
            if (index < 0) throw Refuse($"Undeclared input '{path}'. Add it to the bake step's Inputs.");
            return File.ReadAllBytes(Path.Combine(_folder, "input-" + index));
        }

        /// <summary>Supply the complete contents of one declared output once. Only a successful step publishes its files.</summary>
        public void Write(string path, ReadOnlySpan<byte> bytes)
        {
            if (Array.IndexOf(_outputs, path) < 0) throw Refuse($"Undeclared output '{path}'. Add it to the bake step's Outputs.");
            if (!_pending.TryAdd(path, bytes.ToArray())) throw Refuse($"The bake step wrote '{path}' twice.");
        }

        internal void Finish()
        {
            if (_error != null) throw new InvalidOperationException(_error);
            foreach (string name in _outputs)
                if (!_pending.ContainsKey(name)) throw Refuse($"The bake step did not write '{name}'.");
            for (int i = 0; i < _outputs.Length; ++i) File.WriteAllBytes("output-" + i, _pending[_outputs[i]]);
        }
    }
}
