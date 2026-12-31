// source: own, manual 26 "Development annotations"
using System;
using System.Runtime.Loader;
using System.Text;
using Jage.Native;

namespace Jage
{
    public enum AnnotateStatus : int { Ok = 0, Refused = 1, Busy = 2, BadRequest = 3, IoError = 4, NoDevice = 5 }

    /// <summary>Development annotation overlay and programmatic inbox capture (chapter 26, "Development annotations"). Refused with AnnotateStatus.Refused in release players and servers; zero work when unavailable.</summary>
    public static unsafe class Annotations
    {
        [CalledPerEvent] public static event Action<string>? Saved;
        [CalledPerEvent] public static event Action<string, string>? Failed;

        // a game's handlers go when it leaves (owner null: every game's), which would keep its context loaded
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            Saved = GameHandlers.Drop(Saved, owner);
            Failed = GameHandlers.Drop(Failed, owner);
        }

        public static bool IsAvailable => Engine.Attached && Engine.Api->annotate_available() != 0;

        public static AnnotateStatus OpenOverlay()
        {
            if (!Engine.Attached) return AnnotateStatus.Refused;
            return (AnnotateStatus)Engine.Api->annotate_open(0u);
        }

        /// <summary>Save the current frame with optional marks and the enabled development clip.
        /// Each object in pinsJson or strokesJson can include a string named note (up to 8192 UTF-8 bytes).</summary>
        public static AnnotateStatus Capture(string category, string summary, bool share = false, string? pinsJson = null, string? strokesJson = null)
        {
            if (!Engine.Attached) return AnnotateStatus.Refused;
            if (string.IsNullOrEmpty(category)) return AnnotateStatus.BadRequest;
            var sb = new StringBuilder(256);
            sb.Append("{\"category\":");
            AppendJsonString(sb, category);
            sb.Append(",\"summary\":");
            AppendJsonString(sb, summary ?? "");
            if (!string.IsNullOrWhiteSpace(pinsJson))
            {
                sb.Append(",\"pins\":");
                sb.Append(pinsJson);
            }
            if (!string.IsNullOrWhiteSpace(strokesJson))
            {
                sb.Append(",\"strokes\":");
                sb.Append(strokesJson);
            }
            sb.Append('}');
            byte[] utf8 = Encoding.UTF8.GetBytes(sb.ToString());
            uint flags = share ? Abi.JAGE_ANNOTATE_FLAG_SHARE : 0u;
            fixed (byte* p = utf8) return (AnnotateStatus)Engine.Api->annotate_capture(p, (uint)utf8.Length, flags);
        }

        /// <summary>the system that drains annotation events: first in each frame after Capture; idempotent per simulation</summary>
        public static void Install(GameSetup game) => game.AddRuntime(new PumpSystem());

        private sealed class PumpSystem : ISystem
        {
            public void Declare(SystemBuilder b) => b.Name("Jage.Annotations.Frame").Group(SystemGroup.Presentation).Order(int.MinValue + 1);
            public void OnUpdate(ref SystemContext ctx) => Pump();
        }

        private static byte[] _eventBuffer = new byte[1024];

        public static void Pump()
        {
            if (!IsAvailable) return;
            byte[] buffer = _eventBuffer;
            for (;;)
            {
                uint kind = 0;
                uint n;
                fixed (byte* b = buffer) n = Engine.Api->annotate_event(&kind, b, (uint)buffer.Length);
                if (n == 0) return;
                if (n > buffer.Length)
                {
#pragma warning disable JAGE0018  // Only an annotation larger than the retained buffer grows it.
                    buffer = _eventBuffer = new byte[n];
#pragma warning restore JAGE0018
                    continue;
                }
                string text = Encoding.UTF8.GetString(buffer, 0, (int)n);
                int cut = text.IndexOf('\n');
                string path = cut < 0 ? text : text.Substring(0, cut);
                string detail = cut < 0 ? "" : text.Substring(cut + 1);
                if (kind == Abi.JAGE_ANNOTATE_EVENT_SAVED) GameHandlers.Invoke(Saved, path);
                else if (kind == Abi.JAGE_ANNOTATE_EVENT_FAILED) GameHandlers.Invoke(Failed, path, detail);
            }
        }

        private static void AppendJsonString(StringBuilder sb, string value)
        {
            sb.Append('"');
            for (int i = 0; i < value.Length; ++i)
            {
                char c = value[i];
                if (c == '"') sb.Append("\\\"");
                else if (c == '\\') sb.Append("\\\\");
                else if (c == '\b') sb.Append("\\b");
                else if (c == '\f') sb.Append("\\f");
                else if (c == '\n') sb.Append("\\n");
                else if (c == '\r') sb.Append("\\r");
                else if (c == '\t') sb.Append("\\t");
                else if (c < 0x20) sb.Append($"\\u{(int)c:x4}");
                else sb.Append(c);
            }
            sb.Append('"');
        }
    }
}
