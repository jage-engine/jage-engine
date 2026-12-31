// source: own, manual 22 "Logging"
using System;
using System.Globalization;
using System.Runtime.CompilerServices;
using System.Text;

namespace Jage
{
    /// <summary>A log line formatted into its own buffer on the caller's stack: Log.Info(subsystem, $"...") allocates no string (manual 22, "Logging")</summary>
    [InterpolatedStringHandler]
    public ref struct LogText
    {
        public const int Capacity = 512;

        [InlineArray(Capacity)]
        private struct Chars
        {
            private char _first;
        }

        private Chars _chars;
        private int _length;
        private bool _cut;

        public LogText(int literalLength, int formattedCount)
        {
            _chars = default;
            _length = 0;
            _cut = false;
        }

        public void AppendLiteral(string text) => Append(text.AsSpan());
        public void AppendFormatted(string? text) => Append(text.AsSpan());
        public void AppendFormatted(string? text, int alignment) => Pad(text.AsSpan(), alignment);
        public void AppendFormatted(ReadOnlySpan<char> text) => Append(text);
        public void AppendFormatted(ReadOnlySpan<char> text, int alignment) => Pad(text, alignment);
        public void AppendFormatted<T>(T value) => AppendFormatted(value, 0, null);
        public void AppendFormatted<T>(T value, string? format) => AppendFormatted(value, 0, format);
        public void AppendFormatted<T>(T value, int alignment) => AppendFormatted(value, alignment, null);

        /// <summary>optimised from the first call: the casts below box a value type in unoptimised code</summary>
        [MethodImpl(MethodImplOptions.AggressiveOptimization)]
        public void AppendFormatted<T>(T value, int alignment, string? format)
        {
            if (_cut) return;
            int start = _length;
            if (value is ISpanFormattable)
            {
                if (((ISpanFormattable)value).TryFormat(((Span<char>)_chars)[_length..], out int written, format, CultureInfo.InvariantCulture)) _length += written;
                else Wide(value, format);
            }
            else if (value is IFormattable) Append(((IFormattable)value).ToString(format, CultureInfo.InvariantCulture).AsSpan());
            else if (value is not null) Append(value.ToString().AsSpan());
            Align(start, alignment);
        }

        // a value longer than the rest of the line: formatted on a wider stack buffer, then what fits
        [MethodImpl(MethodImplOptions.AggressiveOptimization)]
        private void Wide<T>(T value, string? format)
        {
            Span<char> wide = stackalloc char[4096];
            if (((ISpanFormattable)value!).TryFormat(wide, out int written, format, CultureInfo.InvariantCulture)) Append(wide[..written]);
            else MarkCut();
        }

        /// <summary>the line's length in characters; a cut line ends in "...", at most Capacity</summary>
        public readonly int Length => _length;

#pragma warning disable JAGE0018  // the text of a written line: the log path
        public override readonly string ToString() => new(((ReadOnlySpan<char>)_chars)[.._length]);
#pragma warning restore JAGE0018

        private void Append(scoped ReadOnlySpan<char> text)
        {
            if (_cut) return;
            Span<char> rest = ((Span<char>)_chars)[_length..];
            int n = Math.Min(rest.Length, text.Length);
            text[..n].CopyTo(rest);
            _length += n;
            if (n < text.Length) MarkCut();
        }

        private void Pad(ReadOnlySpan<char> text, int alignment)
        {
            int start = _length;
            Append(text);
            Align(start, alignment);
        }

        private void Align(int start, int alignment)
        {
            int width = Math.Abs(alignment), written = _length - start;
            if (_cut || written >= width) return;
            int pad = Math.Min(width - written, Capacity - _length);
            Span<char> all = _chars;
            if (alignment > 0)
            {
                all.Slice(start, written).CopyTo(all.Slice(start + pad));
                all.Slice(start, pad).Fill(' ');
            }
            else all.Slice(_length, pad).Fill(' ');
            _length += pad;
            if (pad < width - written) MarkCut();
        }

        // "..." after what was written, so no unwritten character is ever part of the line
        private void MarkCut()
        {
            if (_cut) return;
            _cut = true;
            int end = Math.Min(_length, Capacity - 3);
            ((Span<char>)_chars).Slice(end, 3).Fill('.');
            _length = end + 3;
        }

        // the line's UTF-8 into a buffer of Capacity * 3 bytes; the byte count
        internal readonly int Utf8(Span<byte> buffer) => Encoding.UTF8.GetBytes(((ReadOnlySpan<char>)_chars)[.._length], buffer);
    }
}
