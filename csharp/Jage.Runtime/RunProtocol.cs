// source: own, manual 26 "Run protocol"
using System.Text;

namespace Jage
{
    public static unsafe class RunProtocol
    {
        public static bool Start(string path, double intervalSeconds = 1)
        {
            if (!Engine.Attached) return false;
            byte[] utf8 = Encoding.UTF8.GetBytes(path);
            fixed (byte* p = utf8) return Engine.Api->player_protocol_start(p, (uint)utf8.Length, intervalSeconds) != 0;
        }

        public static bool Stop() => Engine.Attached && Engine.Api->player_protocol_stop() != 0;

        public static bool Mark(string name, string value)
        {
            if (!Engine.Attached) return false;
            byte[] label = Encoding.UTF8.GetBytes(name), text = Encoding.UTF8.GetBytes(value);
            fixed (byte* n = label)
            fixed (byte* v = text) return Engine.Api->player_protocol_mark(n, (uint)label.Length, v, (uint)text.Length) != 0;
        }
    }
}
