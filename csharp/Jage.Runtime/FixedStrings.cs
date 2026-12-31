// source: own, manual 22 "Runtime value members"
using System;

namespace Jage.Collections
{
    public partial struct FixedString32Bytes : IEquatable<FixedString32Bytes>, IEquatable<FixedString64Bytes>, IEquatable<FixedString128Bytes>, IEquatable<FixedString512Bytes>, IEquatable<FixedString4096Bytes>, IEquatable<string>
    {
        public readonly bool Equals(FixedString32Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString64Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString128Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString512Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString4096Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(string? other) => string.Equals(ToString(), other, StringComparison.Ordinal);
        public static bool operator ==(FixedString32Bytes a, string? b) => a.Equals(b);
        public static bool operator !=(FixedString32Bytes a, string? b) => !a.Equals(b);
        public static bool operator ==(string? a, FixedString32Bytes b) => b.Equals(a);
        public static bool operator !=(string? a, FixedString32Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString32Bytes a, FixedString64Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString32Bytes a, FixedString64Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString64Bytes a, FixedString32Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString64Bytes a, FixedString32Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString32Bytes a, FixedString128Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString32Bytes a, FixedString128Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString128Bytes a, FixedString32Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString128Bytes a, FixedString32Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString32Bytes a, FixedString512Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString32Bytes a, FixedString512Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString512Bytes a, FixedString32Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString512Bytes a, FixedString32Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString32Bytes a, FixedString4096Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString32Bytes a, FixedString4096Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString4096Bytes a, FixedString32Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString4096Bytes a, FixedString32Bytes b) => !b.Equals(a);
    }

    public partial struct FixedString64Bytes : IEquatable<FixedString32Bytes>, IEquatable<FixedString64Bytes>, IEquatable<FixedString128Bytes>, IEquatable<FixedString512Bytes>, IEquatable<FixedString4096Bytes>, IEquatable<string>
    {
        public readonly bool Equals(FixedString32Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString64Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString128Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString512Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString4096Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(string? other) => string.Equals(ToString(), other, StringComparison.Ordinal);
        public static bool operator ==(FixedString64Bytes a, string? b) => a.Equals(b);
        public static bool operator !=(FixedString64Bytes a, string? b) => !a.Equals(b);
        public static bool operator ==(string? a, FixedString64Bytes b) => b.Equals(a);
        public static bool operator !=(string? a, FixedString64Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString64Bytes a, FixedString128Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString64Bytes a, FixedString128Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString128Bytes a, FixedString64Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString128Bytes a, FixedString64Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString64Bytes a, FixedString512Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString64Bytes a, FixedString512Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString512Bytes a, FixedString64Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString512Bytes a, FixedString64Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString64Bytes a, FixedString4096Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString64Bytes a, FixedString4096Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString4096Bytes a, FixedString64Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString4096Bytes a, FixedString64Bytes b) => !b.Equals(a);
    }

    public partial struct FixedString128Bytes : IEquatable<FixedString32Bytes>, IEquatable<FixedString64Bytes>, IEquatable<FixedString128Bytes>, IEquatable<FixedString512Bytes>, IEquatable<FixedString4096Bytes>, IEquatable<string>
    {
        public readonly bool Equals(FixedString32Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString64Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString128Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString512Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString4096Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(string? other) => string.Equals(ToString(), other, StringComparison.Ordinal);
        public static bool operator ==(FixedString128Bytes a, string? b) => a.Equals(b);
        public static bool operator !=(FixedString128Bytes a, string? b) => !a.Equals(b);
        public static bool operator ==(string? a, FixedString128Bytes b) => b.Equals(a);
        public static bool operator !=(string? a, FixedString128Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString128Bytes a, FixedString512Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString128Bytes a, FixedString512Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString512Bytes a, FixedString128Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString512Bytes a, FixedString128Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString128Bytes a, FixedString4096Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString128Bytes a, FixedString4096Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString4096Bytes a, FixedString128Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString4096Bytes a, FixedString128Bytes b) => !b.Equals(a);
    }

    public partial struct FixedString512Bytes : IEquatable<FixedString32Bytes>, IEquatable<FixedString64Bytes>, IEquatable<FixedString128Bytes>, IEquatable<FixedString512Bytes>, IEquatable<FixedString4096Bytes>, IEquatable<string>
    {
        public readonly bool Equals(FixedString32Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString64Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString128Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString512Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString4096Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(string? other) => string.Equals(ToString(), other, StringComparison.Ordinal);
        public static bool operator ==(FixedString512Bytes a, string? b) => a.Equals(b);
        public static bool operator !=(FixedString512Bytes a, string? b) => !a.Equals(b);
        public static bool operator ==(string? a, FixedString512Bytes b) => b.Equals(a);
        public static bool operator !=(string? a, FixedString512Bytes b) => !b.Equals(a);
        public static bool operator ==(FixedString512Bytes a, FixedString4096Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString512Bytes a, FixedString4096Bytes b) => !a.Equals(b);
        public static bool operator ==(FixedString4096Bytes a, FixedString512Bytes b) => b.Equals(a);
        public static bool operator !=(FixedString4096Bytes a, FixedString512Bytes b) => !b.Equals(a);
    }

    public partial struct FixedString4096Bytes : IEquatable<FixedString32Bytes>, IEquatable<FixedString64Bytes>, IEquatable<FixedString128Bytes>, IEquatable<FixedString512Bytes>, IEquatable<FixedString4096Bytes>, IEquatable<string>
    {
        public readonly bool Equals(FixedString32Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString64Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString128Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString512Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(FixedString4096Bytes other) => length == other.length && ((ReadOnlySpan<byte>)bytes).Slice(0, length).SequenceEqual(((ReadOnlySpan<byte>)other.bytes).Slice(0, other.length));
        public readonly bool Equals(string? other) => string.Equals(ToString(), other, StringComparison.Ordinal);
        public static bool operator ==(FixedString4096Bytes a, string? b) => a.Equals(b);
        public static bool operator !=(FixedString4096Bytes a, string? b) => !a.Equals(b);
        public static bool operator ==(string? a, FixedString4096Bytes b) => b.Equals(a);
        public static bool operator !=(string? a, FixedString4096Bytes b) => !b.Equals(a);
    }

    /// <summary>the text without a string: $"{name}" in a Log line formats it in place</summary>
    public partial struct FixedString32Bytes : ISpanFormattable
    {
        public readonly bool TryFormat(Span<char> destination, out int charsWritten, ReadOnlySpan<char> format, IFormatProvider? provider) =>
            System.Text.Encoding.UTF8.TryGetChars(((ReadOnlySpan<byte>)bytes).Slice(0, length), destination, out charsWritten);
        public readonly string ToString(string? format, IFormatProvider? provider) => ToString();
    }

    public partial struct FixedString64Bytes : ISpanFormattable
    {
        public readonly bool TryFormat(Span<char> destination, out int charsWritten, ReadOnlySpan<char> format, IFormatProvider? provider) =>
            System.Text.Encoding.UTF8.TryGetChars(((ReadOnlySpan<byte>)bytes).Slice(0, length), destination, out charsWritten);
        public readonly string ToString(string? format, IFormatProvider? provider) => ToString();
    }

    public partial struct FixedString128Bytes : ISpanFormattable
    {
        public readonly bool TryFormat(Span<char> destination, out int charsWritten, ReadOnlySpan<char> format, IFormatProvider? provider) =>
            System.Text.Encoding.UTF8.TryGetChars(((ReadOnlySpan<byte>)bytes).Slice(0, length), destination, out charsWritten);
        public readonly string ToString(string? format, IFormatProvider? provider) => ToString();
    }

    public partial struct FixedString512Bytes : ISpanFormattable
    {
        public readonly bool TryFormat(Span<char> destination, out int charsWritten, ReadOnlySpan<char> format, IFormatProvider? provider) =>
            System.Text.Encoding.UTF8.TryGetChars(((ReadOnlySpan<byte>)bytes).Slice(0, length), destination, out charsWritten);
        public readonly string ToString(string? format, IFormatProvider? provider) => ToString();
    }

    public partial struct FixedString4096Bytes : ISpanFormattable
    {
        public readonly bool TryFormat(Span<char> destination, out int charsWritten, ReadOnlySpan<char> format, IFormatProvider? provider) =>
            System.Text.Encoding.UTF8.TryGetChars(((ReadOnlySpan<byte>)bytes).Slice(0, length), destination, out charsWritten);
        public readonly string ToString(string? format, IFormatProvider? provider) => ToString();
    }
}
