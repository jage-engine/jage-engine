// source: own, manual 26 "Player and zone reports"
using System;
using System.Text;
using Jage.Native;

namespace Jage
{
    /// <summary>Player reports for a project's self-hosted EU endpoint. Disabled at every start.</summary>
    public static unsafe class Reports
    {
        /// <summary>Apply the project's deployment and the player's current consent. Withdrawing clears pending reports.</summary>
        public static bool Configure(string endpoint, bool selfHostedEu, bool consent)
        {
            if (!Engine.Attached) return false;
            using var url = new Utf8(endpoint, stackalloc byte[256]);
            return Engine.Api->report_configure(url.Ptr, url.Length, selfHostedEu ? 1 : 0, consent ? 1 : 0) != 0;
        }

        /// <summary>True while this player has opted in and the local queue is ready.</summary>
        public static bool Enabled => Engine.Attached && Engine.Api->report_enabled() != 0;

        /// <summary>Number of reports awaiting delivery, including an upload in progress.</summary>
        public static uint Pending => Engine.Attached ? Engine.Api->report_pending() : 0;

        /// <summary>Queue one confirmed report. Returns its receipt or an empty string on refusal. Only pass reviewed, top-down RGBA8 pixels.</summary>
        public static string Submit(string category, string text, string scene, Vec3 position, bool confirmed,
                                    ReadOnlySpan<byte> rgba = default, int width = 0, int height = 0)
        {
            if (!Enabled || !confirmed || string.IsNullOrWhiteSpace(text) || text.Length > 8192 ||
                string.IsNullOrEmpty(category) || category.Length > 32 || category.Contains('\0') || width < 0 || height < 0) return "";
            Span<byte> name = stackalloc byte[128];
            using var message = new Utf8(text, stackalloc byte[512]);
            using var location = new Utf8(scene, stackalloc byte[128]);
            float* point = stackalloc float[3] { position.x, position.y, position.z };
            byte* id = stackalloc byte[32];
            fixed (byte* pixels = rgba)
                return Engine.Api->report_submit(Text.Utf8Z(category, name), message.Ptr, message.Length, location.Ptr, location.Length,
                    point, pixels, (uint)rgba.Length, (uint)width, (uint)height, 1, id) == 1 ? Encoding.ASCII.GetString(id, 32) : "";
        }
    }
}
