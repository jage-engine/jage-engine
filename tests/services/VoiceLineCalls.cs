using System;
using System.Runtime.InteropServices;
using Jage;
using Jage.Audio;
using Jage.Components;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static string s_said = "";
        private static VoiceLine s_line;
        private static Entity s_mara;
        private static void LineBegan(VoiceLine line, string term) => s_said += "<" + term + (line == s_line ? "" : "?") + ">";
        private static void LineOver(VoiceLine line, string term) => s_said += "</" + term + (line == s_line ? "" : "?") + ">";
        private static void LineText(string text, string speaker) => s_said += text + "/" + speaker + "|";

        /// a line from an entity in the language the game runs in, heard over the frames the test renders between the calls
        [UnmanagedCallersOnly]
        public static int VoiceLineSay(byte* utf8, int length) => Call(utf8, length, r =>
        {
            s_said = "";
            VoiceOver.Started += LineBegan;
            VoiceOver.Ended += LineOver;
            VoiceOver.SubtitleChanged += LineText;
            s_mara = r.World.Create<Transform>();
            s_line = VoiceOver.Say("crew/greet", r.World, s_mara);
            r.Put("playing", $"{s_line.IsPlaying} {VoiceOver.Of(s_mara) == s_line} {default(VoiceLine).IsPlaying} {VoiceOver.Say("crew/nobody") == default}");
        });

        [UnmanagedCallersOnly]
        public static int VoiceLineHear(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var frame = typeof(Services).GetField("FrameEnded", System.Reflection.BindingFlags.Static | System.Reflection.BindingFlags.NonPublic);
            (frame?.GetValue(null) as Action<float>)?.Invoke(0.01f);
            Span<float> mouth = stackalloc float[VoiceLine.VisemeCount];
            bool spoken = s_line.Visemes(mouth);
            float open = 1 - mouth[(int)Viseme.Sil];
            r.Put("told", s_said);
            r.Put("mouth", $"{spoken} {open > 0.3f} {s_line.IsSilent}");
            r.Put("length", s_line.Length > 1.55f && s_line.Length < 1.65f && s_line.Seconds > 0);
            if (r.Args.Length == 0) return;
            s_line.Stop();
            (frame?.GetValue(null) as Action<float>)?.Invoke(0.01f);
            r.Put("stopped", $"{s_line.IsPlaying} {s_said.EndsWith("</crew/greet>")}");
            VoiceOver.Started -= LineBegan;
            VoiceOver.Ended -= LineOver;
            VoiceOver.SubtitleChanged -= LineText;
        });

        private static string s_words = "";
        private static void Words(string text, string speaker) => s_words = text + "/" + speaker;

        /// two people talk at once, one label shows it: the step comes from the test, the words after it go back
        [UnmanagedCallersOnly]
        public static int VoiceLinesTogether(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var frame = typeof(Services).GetField("FrameEnded", System.Reflection.BindingFlags.Static | System.Reflection.BindingFlags.NonPublic);
            switch (r.Args[0])
            {
                case "first": s_words = "none"; VoiceOver.SubtitleChanged += Words; VoiceOver.Say("crew/greet", r.World, r.World.Create<Transform>()); break;
                case "second": s_line = VoiceOver.Say("crew/greet", r.World, r.World.Create<Transform>()); break;
                case "off": Subtitles.Enabled = false; break;
                case "on": Subtitles.Enabled = true; break;
                case "stop": s_line.Stop(); break;
            }
            (frame?.GetValue(null) as Action<float>)?.Invoke(0.01f);
            r.Put("words", s_words);
            if (r.Args[0] == "stop") VoiceOver.SubtitleChanged -= Words;
        });
    }
}
