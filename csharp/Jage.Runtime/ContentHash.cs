// source: eastlake2026, own, manual 22 "Content hashes"
using System;
using Jage.Native;

namespace Jage
{
    public partial struct ContentHash : IEquatable<ContentHash>, IComparable<ContentHash>
    {
        public ContentHash(ulong high, ulong low) { this.high = high; this.low = low; }
        public static ContentHash Invalid => default;
        public readonly bool IsValid => high != 0 || low != 0;

        public readonly bool Equals(ContentHash other) => high == other.high && low == other.low;
        public override readonly bool Equals(object? other) => other is ContentHash hash && Equals(hash);
        public readonly int CompareTo(ContentHash other)
        {
            int order = high.CompareTo(other.high);
            return order != 0 ? order : low.CompareTo(other.low);
        }

        public override readonly int GetHashCode()
        {
            unchecked
            {
                uint h = 2166136261;
                h = (h ^ (uint)(high >> 32)) * 16777619;
                h = (h ^ (uint)high) * 16777619;
                h = (h ^ (uint)(low >> 32)) * 16777619;
                return (int)((h ^ (uint)low) * 16777619);
            }
        }

        public static bool operator ==(ContentHash a, ContentHash b) => a.Equals(b);
        public static bool operator !=(ContentHash a, ContentHash b) => !a.Equals(b);
        public static bool operator <(ContentHash a, ContentHash b) => a.CompareTo(b) < 0;
        public static bool operator >(ContentHash a, ContentHash b) => a.CompareTo(b) > 0;
        public static bool operator <=(ContentHash a, ContentHash b) => a.CompareTo(b) <= 0;
        public static bool operator >=(ContentHash a, ContentHash b) => a.CompareTo(b) >= 0;

        public static bool TryParse(string? text, out ContentHash hash) => TryParse(text.AsSpan(), out hash);

        public static bool TryParse(ReadOnlySpan<char> text, out ContentHash hash)
        {
            hash = default;
            if (text.Length != 32) return false;
            ulong high = 0, low = 0;
            for (int i = 0; i < text.Length; ++i)
            {
                char c = text[i];
                int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                if (digit < 0) return false;
                if (i < 16) high = (high << 4) | (uint)digit;
                else low = (low << 4) | (uint)digit;
            }
            hash = new ContentHash(high, low);
            return true;
        }

        public static ContentHash Parse(string? text) => TryParse(text, out var hash) ? hash : Invalid;
        public static ContentHash Parse(ReadOnlySpan<char> text) => TryParse(text, out var hash) ? hash : Invalid;

        public readonly bool TryFormat(Span<char> destination, out int written)
        {
            written = 0;
            if (destination.Length < 32) return false;
            const string digits = "0123456789abcdef";
            for (int i = 0; i < 16; ++i)
            {
                int shift = 60 - 4 * i;
                destination[i] = digits[(int)((high >> shift) & 15)];
                destination[i + 16] = digits[(int)((low >> shift) & 15)];
            }
            written = 32;
            return true;
        }

        public override readonly string ToString()
        {
            Span<char> text = stackalloc char[32];
            TryFormat(text, out _);
            return new string(text);
        }

        public static unsafe ContentHash Compute(ReadOnlySpan<byte> bytes)
        {
            if (!Engine.Attached) return Invalid;
            ulong* halves = stackalloc ulong[2];
            fixed (byte* data = bytes)
                return Engine.Api->content_hash_compute(data, (uint)bytes.Length, halves) != 0 ? new ContentHash(halves[0], halves[1]) : Invalid;
        }

        public static unsafe ContentHash Compute(string? text)
        {
            if (!Engine.Attached) return Invalid;
            using var utf8 = new Utf8(text, stackalloc byte[512]);
            return Compute(new ReadOnlySpan<byte>(utf8.Ptr, (int)utf8.Length));
        }
    }

    public sealed unsafe class ContentHashStream : IDisposable
    {
        private readonly JageApi* _api;
        private void* _stream;

        public ContentHashStream()
        {
            _api = Engine.Api;
            _stream = _api != null ? _api->content_hash_create() : null;
        }

        public bool IsCreated => _stream != null;

        public bool Append(ReadOnlySpan<byte> bytes)
        {
            if (_stream == null) return false;
            int result;
            fixed (byte* data = bytes) result = _api->content_hash_append(_stream, data, (uint)bytes.Length);
            GC.KeepAlive(this);
            return result != 0;
        }

        public bool Append(string? text)
        {
            if (_stream == null) return false;
            using var utf8 = new Utf8(text, stackalloc byte[512]);
            return Append(new ReadOnlySpan<byte>(utf8.Ptr, (int)utf8.Length));
        }

        public ContentHash Finish()
        {
            if (_stream == null) return ContentHash.Invalid;
            ulong* halves = stackalloc ulong[2];
            int result = _api->content_hash_finish(_stream, halves);
            GC.KeepAlive(this);
            return result != 0 ? new ContentHash(halves[0], halves[1]) : ContentHash.Invalid;
        }

        public bool Reset()
        {
            if (_stream == null) return false;
            int result = _api->content_hash_reset(_stream);
            GC.KeepAlive(this);
            return result != 0;
        }

        private void Release()
        {
            if (_stream == null) return;
            _api->content_hash_destroy(_stream);
            _stream = null;
        }

        public void Dispose() { Release(); GC.SuppressFinalize(this); }
        ~ContentHashStream() { Release(); }
    }
}
