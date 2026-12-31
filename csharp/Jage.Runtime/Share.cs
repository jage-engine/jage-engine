// source: own, manual 04 "Gallery and share sheet"
using System;
using System.Runtime.Loader;
using System.Text;
using Jage.Native;

namespace Jage
{
    public enum ShareStatus { Ok, NotSupported, Busy, InvalidRequest, NoFile }
    public enum ShareOutcome { Saved, Shared, Dismissed, Denied, Failed }
    public enum ShareBackend { System, Null }

    public readonly record struct ShareRequest(ulong Id, ShareStatus Status)
    {
        public bool Ok => Status == ShareStatus.Ok;
    }

    /// <summary>The system photo gallery and share sheet on Android and iOS (manual 04, "Gallery and share sheet"); elsewhere every call answers NotSupported and Reason says why. Completed is raised at the frame's end on the frame thread.</summary>
    public static unsafe class Share
    {
        public static bool GalleryAvailable => (State & Abi.JAGE_SHARE_GALLERY) != 0;
        public static bool SheetAvailable => (State & Abi.JAGE_SHARE_SHEET) != 0;
        /// <summary>Whether SaveToGallery may name an album; AlbumReason says why not (iOS: player.usage.photo_album is not set).</summary>
        public static bool AlbumAvailable => (State & Abi.JAGE_SHARE_ALBUM) != 0;
        /// <summary>A request is open until its Completed is raised; another one meanwhile answers Busy.</summary>
        public static bool IsOpen => (State & Abi.JAGE_SHARE_OPEN) != 0;
        public static string Backend => Engine.Attached ? NativeText.Read(Abi.JAGE_SHARE_TEXT_BACKEND, Engine.Api->share_text_snapshot) : "none";
        public static string Reason => Engine.Attached ? NativeText.Read(Abi.JAGE_SHARE_TEXT_REASON, Engine.Api->share_text_snapshot) : "";
        public static string AlbumReason => Engine.Attached ? NativeText.Read(Abi.JAGE_SHARE_TEXT_ALBUM_REASON, Engine.Api->share_text_snapshot) : "";
        /// <summary>In a Completed handler for Saved: why the item went in without the album it named (iOS without read-write access); else empty.</summary>
        public static string AlbumSkipped { get; private set; } = "";

        public static void Select(ShareBackend backend)
        {
            if (Engine.Attached) Engine.Api->share_select(backend == ShareBackend.Null ? 1u : 0u);
        }

        /// <summary>A PNG or JPEG image or an MP4 or MOV video: absolute (Capture.PhotoWritten's path) or relative to the folder Capture writes into; the system asks for its permission first where it has one. album: the album it goes into, made on first use (Android Pictures/&lt;album&gt; or Movies/&lt;album&gt;); null: the gallery's top level; empty, a separator or over 100 bytes: InvalidRequest.</summary>
        public static ShareRequest SaveToGallery(string path, string? name = null, string? album = null)
        {
            if (!Engine.Attached) return new ShareRequest(0, ShareStatus.NotSupported);
            Watch();
            using var p = new Utf8(path, stackalloc byte[512]);
            using var n = new Utf8(name, stackalloc byte[256]);
            ulong id = 0;
            int s;
            if (album == null) s = Engine.Api->share_save(p.Ptr, p.Length, n.Ptr, n.Length, &id);
            else
            {
                using var a = new Utf8(album, stackalloc byte[256]);
                s = Engine.Api->share_save_album(p.Ptr, p.Length, n.Ptr, n.Length, a.Ptr, a.Length, &id);
            }
            return new ShareRequest(id, (ShareStatus)s);
        }

        /// <summary>The system's share sheet with a subject for mail targets, a text and up to 8 files.</summary>
        public static ShareRequest OpenSheet(string? subject, string? text, params string[] files)
        {
            if (!Engine.Attached) return new ShareRequest(0, ShareStatus.NotSupported);
            Watch();
            foreach (string f in files)
            {
                if (string.IsNullOrEmpty(f) || f.Contains('\n')) return new ShareRequest(0, ShareStatus.InvalidRequest);
            }
            using var su = new Utf8(subject, stackalloc byte[256]);
            using var t = new Utf8(text, stackalloc byte[512]);
            using var l = new Utf8(string.Join('\n', files), stackalloc byte[512]);
            ulong id = 0;
            int s = Engine.Api->share_open(su.Ptr, su.Length, t.Ptr, t.Length, l.Ptr, l.Length, &id);
            return new ShareRequest(id, (ShareStatus)s);
        }

        /// <summary>id, outcome and its detail: Saved the gallery's id of the item, Shared the target the system names, Denied and Failed why.</summary>
        [CalledPerEvent] public static event Action<ulong, ShareOutcome, string>? Completed { add { Watch(); _completed += value; } remove => _completed -= value; }
        private static event Action<ulong, ShareOutcome, string>? _completed;

        internal static void DropGameHandlers(AssemblyLoadContext? owner) => _completed = GameHandlers.Drop(_completed, owner);

        /// <summary>The null backend's script, for a game's tests.</summary>
        public static class Null
        {
            /// <summary>album: whether a save may name an album; albumSkip: why a save naming one goes in without it (null: it goes in).</summary>
            public static void Configure(bool gallery = true, bool sheet = true, bool hold = false, ShareOutcome save = ShareOutcome.Saved, ShareOutcome share = ShareOutcome.Shared, string? reason = null,
                                         bool album = true, string? albumSkip = null)
            {
                if (!Engine.Attached) return;
                uint bits = (gallery ? Abi.JAGE_SHARE_NULL_GALLERY : 0u) | (sheet ? Abi.JAGE_SHARE_NULL_SHEET : 0u) | (hold ? Abi.JAGE_SHARE_NULL_HOLD : 0u) |
                            (album ? Abi.JAGE_SHARE_NULL_ALBUM : 0u) | ((uint)save << 8) | ((uint)share << 16);
                using var r = new Utf8(reason, stackalloc byte[256]);
                Engine.Api->share_null(Abi.JAGE_SHARE_NULL_CONFIGURE, bits, r.Ptr, r.Length);
                if (string.IsNullOrEmpty(albumSkip)) return;
                using var k = new Utf8(albumSkip, stackalloc byte[256]);
                Engine.Api->share_null(Abi.JAGE_SHARE_NULL_ALBUM_SKIP, 0u, k.Ptr, k.Length);
            }
            /// <summary>Ends the held request; false when none is held.</summary>
            public static bool Complete(ShareOutcome outcome, string? detail = null)
            {
                if (!Engine.Attached) return false;
                using var d = new Utf8(detail, stackalloc byte[256]);
                return Engine.Api->share_null(Abi.JAGE_SHARE_NULL_COMPLETE, (uint)outcome, d.Ptr, d.Length) == 1;
            }
        }

        internal static bool Watching { get; private set; }
        private static byte[] _detail = Array.Empty<byte>();

        private static uint State => Engine.Attached ? Engine.Api->share_state() : 0u;

        // The frame-end handler, added on the first use of the class.
        private static void Watch()
        {
            if (Watching) return;
            Watching = true;
            if (_detail.Length == 0) _detail = new byte[256];
            Services.FrameEnded += _ => Raise();
        }

        internal static void Raise()
        {
            if (!Engine.Attached) return;
            ulong id = 0;
            uint outcome = 0;
            for (;;)
            {
                uint n;
                fixed (byte* b = _detail) n = Engine.Api->share_event(&id, &outcome, b, (uint)_detail.Length);
                if (n == 0) return;
                if (n - 1 > _detail.Length)
                {
                    _detail = new byte[n];
                    continue;
                }
                string detail = Encoding.UTF8.GetString(_detail, 0, (int)(n - 1));
                AlbumSkipped = (ShareOutcome)outcome == ShareOutcome.Saved ? NativeText.Read(Abi.JAGE_SHARE_TEXT_ALBUM_SKIPPED, Engine.Api->share_text_snapshot) : "";
                GameHandlers.Invoke(_completed, id, (ShareOutcome)outcome, detail);
            }
        }
    }
}
