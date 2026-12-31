using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;

namespace Jage.Testing
{
    public class ExpectationFailedException : Exception
    {
        public ExpectationFailedException(string message) : base(message) { }
    }

    /// <summary>Thrown by Expect.Ignore: the test is reported ignored.</summary>
    public sealed class IgnoreException : Exception
    {
        public IgnoreException(string message) : base(message) { }
    }

    /// <summary>Thrown by Assume: an assumption of the test does not hold, the test is reported inconclusive (NUnit's Assume).</summary>
    public sealed class InconclusiveException : Exception
    {
        public InconclusiveException(string message) : base(message) { }
    }

    /// <summary>NUnit's Assume.That: the checks of Expect, a failed one ends the test inconclusive instead of failed.</summary>
    public static class Assume
    {
        public static void That(Action check)
        {
            try { check(); }
            catch (ExpectationFailedException e) { throw new InconclusiveException(e.Message); }
        }
    }

    /// <summary>Thrown by Expect.Pass: the test is reported passed.</summary>
    public sealed class PassException : Exception
    {
        public PassException(string message) : base(message) { }
    }

    /// <summary>Every check throws ExpectationFailedException; the trailing message is composite-formatted when arguments follow it.</summary>
    public static class Expect
    {
        public static void Equal(object? expected, object? actual, string? message = null, params object?[] args)
        {
            if (!AreEqual(expected, actual)) throw Failure(message, args, Mismatch("Expected: ", expected, actual));
        }

        public static void NotEqual(object? expected, object? actual, string? message = null, params object?[] args)
        {
            if (AreEqual(expected, actual)) throw Failure(message, args, "Expected: not " + Describe(expected) + "\nBut was:  " + Describe(actual));
        }

        public static void Near(double expected, double actual, double tolerance, string? message = null, params object?[] args)
        {
            bool same = (double.IsNaN(expected) && double.IsNaN(actual)) || expected.Equals(actual) || Math.Abs(expected - actual) <= tolerance;
            if (!same) throw Failure(message, args, "Expected: " + Describe(expected) + " +/- " + Describe(tolerance) + "\nBut was:  " + Describe(actual));
        }

        public static void True(bool condition, string? message = null, params object?[] args)
        {
            if (!condition) throw Failure(message, args, "Expected: True\nBut was:  False");
        }

        public static void False(bool condition, string? message = null, params object?[] args)
        {
            if (condition) throw Failure(message, args, "Expected: False\nBut was:  True");
        }

        public static void Null(object? value, string? message = null, params object?[] args)
        {
            if (value != null) throw Failure(message, args, "Expected: null\nBut was:  " + Describe(value));
        }

        public static void NotNull([NotNull] object? value, string? message = null, params object?[] args)
        {
            if (value == null) throw Failure(message, args, "Expected: not null\nBut was:  null");
        }

        public static void Greater(object? a, object? b, string? message = null, params object?[] args)
        {
            if (Order(a, b) <= 0) throw Failure(message, args, "Expected: greater than " + Describe(b) + "\nBut was:  " + Describe(a));
        }

        public static void GreaterOrEqual(object? a, object? b, string? message = null, params object?[] args)
        {
            if (Order(a, b) < 0) throw Failure(message, args, "Expected: greater than or equal to " + Describe(b) + "\nBut was:  " + Describe(a));
        }

        public static void Less(object? a, object? b, string? message = null, params object?[] args)
        {
            if (Order(a, b) >= 0) throw Failure(message, args, "Expected: less than " + Describe(b) + "\nBut was:  " + Describe(a));
        }

        public static void LessOrEqual(object? a, object? b, string? message = null, params object?[] args)
        {
            if (Order(a, b) > 0) throw Failure(message, args, "Expected: less than or equal to " + Describe(b) + "\nBut was:  " + Describe(a));
        }

        /// <summary>low and high are inclusive</summary>
        public static void InRange(object? actual, object? low, object? high, string? message = null, params object?[] args)
        {
            if (Order(actual, low) < 0 || Order(actual, high) > 0) throw Failure(message, args, "Expected: in range " + Describe(low) + " to " + Describe(high) + "\nBut was:  " + Describe(actual));
        }

        [DoesNotReturn]
        public static void Fail(string? message = null, params object?[] args) => throw new ExpectationFailedException(Format(message, args));

        [DoesNotReturn]
        public static void Ignore(string? message = null, params object?[] args) => throw new IgnoreException(Format(message, args));

        [DoesNotReturn]
        public static void Pass(string? message = null, params object?[] args) => throw new PassException(Format(message, args));

        /// <summary>the exception must be exactly T, like NUnit's Throws</summary>
        public static T Throws<T>(Action code, string? message = null, params object?[] args) where T : Exception
        {
            try
            {
                code();
            }
            catch (Exception e)
            {
                if (e.GetType() == typeof(T)) return (T)e;
                throw Failure(message, args, "Expected: " + typeof(T).FullName + "\nBut was:  " + e.GetType().FullName + ": " + e.Message);
            }
            throw Failure(message, args, "Expected: " + typeof(T).FullName + "\nBut was:  no exception");
        }

        // the managed bytes the calling thread allocated while `code` ran once (NUnit's allocation constraints measure one call)
        private static long Allocated(Action code)
        {
            var before = ThreadAllocations.StartEmpty();
            code();
            return before.Bytes;
        }

        public static void AllocatesGC(Action code, string? message = null, params object?[] args)
        {
            long bytes = Allocated(code);
            if (bytes <= 0) throw Failure(message, args, "Expected: the action allocates managed memory\nBut was:  no allocation");
        }

        public static void AllocationFree(Action code, string? message = null, params object?[] args)
        {
            long bytes = Allocated(code);
            if (bytes > 0) throw Failure(message, args, "Expected: the action allocates no managed memory\nBut was:  " + bytes + " bytes");
        }

        public static void NoThrow(Action code, string? message = null, params object?[] args)
        {
            try
            {
                code();
            }
            catch (Exception e)
            {
                throw Failure(message, args, "Expected: no exception\nBut was:  " + e.GetType().FullName + ": " + e.Message);
            }
        }

        /// <summary>a string holds a substring or a char, any other collection an element equal to `expected`</summary>
        public static void Contains(object? expected, object? collection, string? message = null, params object?[] args)
        {
            if (!Has(expected, collection)) throw Failure(message, args, "Expected: " + Describe(collection) + " contains " + Describe(expected));
        }

        public static void NotContains(object? expected, object? collection, string? message = null, params object?[] args)
        {
            if (Has(expected, collection)) throw Failure(message, args, "Expected: " + Describe(collection) + " does not contain " + Describe(expected));
        }

        public static void Empty(object? value, string? message = null, params object?[] args)
        {
            if (!IsEmpty(value)) throw Failure(message, args, "Expected: empty\nBut was:  " + Describe(value));
        }

        public static void NotEmpty(object? value, string? message = null, params object?[] args)
        {
            if (IsEmpty(value)) throw Failure(message, args, "Expected: not empty\nBut was:  " + Describe(value));
        }

        public static void Same(object? expected, object? actual, string? message = null, params object?[] args)
        {
            if (!ReferenceEquals(expected, actual)) throw Failure(message, args, "Expected: same instance as " + Describe(expected) + "\nBut was:  " + Describe(actual));
        }

        public static void NotSame(object? expected, object? actual, string? message = null, params object?[] args)
        {
            if (ReferenceEquals(expected, actual)) throw Failure(message, args, "Expected: not the same instance as " + Describe(expected));
        }

        public static void SequenceEqual(IEnumerable expected, IEnumerable actual, string? message = null, params object?[] args)
        {
            if (!SequencesEqual(expected, actual, out string detail)) throw Failure(message, args, Mismatch("Expected: ", expected, actual) + "\n" + detail);
        }

        /// <summary>the same elements in any order</summary>
        public static void Equivalent(IEnumerable expected, IEnumerable actual, string? message = null, params object?[] args)
        {
            var rest = new List<object?>();
            foreach (object? o in actual) rest.Add(o);
            var missing = new List<object?>();
            foreach (object? e in expected)
            {
                int at = rest.FindIndex(x => AreEqual(e, x));
                if (at < 0) missing.Add(e);
                else rest.RemoveAt(at);
            }
            if (missing.Count == 0 && rest.Count == 0) return;
            throw Failure(message, args, Mismatch("Expected: equivalent to ", expected, actual) + "\nMissing:  " + Describe(missing) + "\nExtra:    " + Describe(rest));
        }

        public static void Unique(IEnumerable items, string? message = null, params object?[] args)
        {
            var all = new List<object?>();
            foreach (object? o in items) all.Add(o);
            for (int i = 0; i < all.Count; ++i)
                for (int j = i + 1; j < all.Count; ++j)
                    if (AreEqual(all[i], all[j])) throw Failure(message, args, "Expected: unique items\nBut was:  " + Describe(all[i]) + " at index " + i + " and " + j);
        }

        /// <summary>ascending, equal neighbours allowed</summary>
        public static void Ordered(IEnumerable items, string? message = null, params object?[] args)
        {
            object? previous = null;
            int index = 0;
            foreach (object? o in items)
            {
                if (index > 0 && Order(previous, o) > 0) throw Failure(message, args, "Expected: ordered items\nBut was:  " + Describe(previous) + " before " + Describe(o) + " at index " + index);
                previous = o;
                ++index;
            }
        }

        public static T InstanceOf<T>(object? value, string? message = null, params object?[] args)
        {
            if (value is T t) return t;
            throw Failure(message, args, "Expected: instance of " + typeof(T).FullName + "\nBut was:  " + (value == null ? "null" : value.GetType().FullName));
        }

        public static void NotInstanceOf<T>(object? value, string? message = null, params object?[] args)
        {
            if (value is T) throw Failure(message, args, "Expected: not an instance of " + typeof(T).FullName + "\nBut was:  " + value?.GetType().FullName);
        }

        public static void StartsWith(string expected, string actual, string? message = null, params object?[] args)
        {
            if (actual == null || !actual.StartsWith(expected, StringComparison.Ordinal)) throw Failure(message, args, "Expected: starts with " + Describe(expected) + "\nBut was:  " + Describe(actual));
        }

        public static void EndsWith(string expected, string actual, string? message = null, params object?[] args)
        {
            if (actual == null || !actual.EndsWith(expected, StringComparison.Ordinal)) throw Failure(message, args, "Expected: ends with " + Describe(expected) + "\nBut was:  " + Describe(actual));
        }

        public static void Matches(string pattern, string actual, string? message = null, params object?[] args)
        {
            if (actual == null || !Regex.IsMatch(actual, pattern)) throw Failure(message, args, "Expected: matches " + Describe(pattern) + "\nBut was:  " + Describe(actual));
        }

        public static void NotMatches(string pattern, string actual, string? message = null, params object?[] args)
        {
            if (actual != null && Regex.IsMatch(actual, pattern)) throw Failure(message, args, "Expected: does not match " + Describe(pattern) + "\nBut was:  " + Describe(actual));
        }

        public static void None(IEnumerable items, Func<object?, bool> predicate, string? message = null, params object?[] args)
        {
            foreach (object? o in items)
                if (predicate(o)) throw Failure(message, args, "Expected: no item satisfies the condition\nBut was:  " + Describe(o) + " does");
        }

        public static void All(IEnumerable items, Func<object?, bool> predicate, string? message = null, params object?[] args)
        {
            foreach (object? o in items)
                if (!predicate(o)) throw Failure(message, args, "Expected: every item satisfies the condition\nBut was:  " + Describe(o) + " does not");
        }

        /// <summary>every item of subset is in superset</summary>
        public static void Superset(IEnumerable superset, IEnumerable subset, string? message = null, params object?[] args)
        {
            var all = superset.Cast<object?>().ToList();
            foreach (object? o in subset)
                if (!all.Any(x => Equals(x, o))) throw Failure(message, args, "Expected: a superset of the subset\nBut was:  " + Describe(o) + " is missing");
        }

        /// <summary>typed conditions over typed items</summary>
        public static void None<T>(IEnumerable<T> items, Func<T, bool> predicate, string? message = null, params object?[] args)
        {
            foreach (T o in items)
                if (predicate(o)) throw Failure(message, args, "Expected: no item satisfies the condition\nBut was:  " + Describe(o) + " does");
        }

        public static void All<T>(IEnumerable<T> items, Func<T, bool> predicate, string? message = null, params object?[] args)
        {
            foreach (T o in items)
                if (!predicate(o)) throw Failure(message, args, "Expected: every item satisfies the condition\nBut was:  " + Describe(o) + " does not");
        }

        private static string Format(string? message, object?[]? args)
        {
            if (string.IsNullOrEmpty(message)) return "";
            if (args == null || args.Length == 0) return message;
            try { return string.Format(CultureInfo.InvariantCulture, message, args); }
            catch (FormatException) { return message; }
        }

        private static ExpectationFailedException Failure(string? message, object?[]? args, string text)
        {
            string user = Format(message, args);
            return new ExpectationFailedException(user.Length == 0 ? text : user + "\n" + text);
        }

        private static string Mismatch(string label, object? expected, object? actual)
        {
            string text = label + Describe(expected) + "\nBut was:  " + Describe(actual);
            if (expected is string a && actual is string b)
            {
                int i = 0;
                while (i < a.Length && i < b.Length && a[i] == b[i]) ++i;
                text += "\nThe strings differ at index " + i + " (lengths " + a.Length + " and " + b.Length + ")";
            }
            return text;
        }

        private static bool IsNumber(object? o) => o is sbyte or byte or short or ushort or int or uint or long or ulong or float or double or decimal;

        // numbers of any primitive type compare by value: 5, 5L and 5.0 are one number
        private static int CompareNumbers(object a, object b)
        {
            if (a is float or double || b is float or double) return Convert.ToDouble(a, CultureInfo.InvariantCulture).CompareTo(Convert.ToDouble(b, CultureInfo.InvariantCulture));
            return Convert.ToDecimal(a, CultureInfo.InvariantCulture).CompareTo(Convert.ToDecimal(b, CultureInfo.InvariantCulture));
        }

        private static int Order(object? a, object? b)
        {
            if (a == null || b == null) throw new ExpectationFailedException("Cannot compare " + Describe(a) + " with " + Describe(b));
            if (IsNumber(a) && IsNumber(b)) return CompareNumbers(a, b);
            if (a is IComparable c)
            {
                try { return c.CompareTo(b); }
                catch (ArgumentException) { }
            }
            throw new ExpectationFailedException("Cannot compare " + a.GetType().FullName + " with " + b.GetType().FullName);
        }

        internal static bool AreEqual(object? a, object? b)
        {
            if (ReferenceEquals(a, b)) return true;
            if (a == null || b == null) return false;
            if (IsNumber(a) && IsNumber(b)) return CompareNumbers(a, b) == 0;
            if (a is string || b is string) return a.Equals(b);
            if (a is IEnumerable ea && b is IEnumerable eb) return SequencesEqual(ea, eb, out _);
            return a.Equals(b);
        }

        private static bool SequencesEqual(IEnumerable expected, IEnumerable actual, out string detail)
        {
            detail = "";
            if (expected == null || actual == null)
            {
                detail = expected == actual ? "" : "One sequence is null";
                return expected == actual;
            }
            IEnumerator e = expected.GetEnumerator(), a = actual.GetEnumerator();
            try
            {
                for (int i = 0; ; ++i)
                {
                    bool hasE = e.MoveNext(), hasA = a.MoveNext();
                    if (!hasE && !hasA) return true;
                    if (hasE != hasA)
                    {
                        detail = "The " + (hasE ? "actual" : "expected") + " sequence ends at index " + i;
                        return false;
                    }
                    if (!AreEqual(e.Current, a.Current))
                    {
                        detail = "The sequences differ at index " + i + ": expected " + Describe(e.Current) + ", actual " + Describe(a.Current);
                        return false;
                    }
                }
            }
            finally
            {
                (e as IDisposable)?.Dispose();
                (a as IDisposable)?.Dispose();
            }
        }

        private static bool Has(object? expected, object? collection)
        {
            if (collection is string text)
            {
                if (expected is string part) return text.Contains(part, StringComparison.Ordinal);
                if (expected is char c) return text.Contains(c);
                throw new ExpectationFailedException("A string contains a string or a char, not " + Describe(expected));
            }
            if (collection is IEnumerable items)
            {
                foreach (object? o in items)
                    if (AreEqual(expected, o)) return true;
                return false;
            }
            throw new ExpectationFailedException("Expected a string or a collection, but was " + Describe(collection));
        }

        private static bool IsEmpty(object? value)
        {
            if (value is string s) return s.Length == 0;
            if (value is ICollection c) return c.Count == 0;
            if (value is IEnumerable e)
            {
                IEnumerator it = e.GetEnumerator();
                try { return !it.MoveNext(); }
                finally { (it as IDisposable)?.Dispose(); }
            }
            throw new ExpectationFailedException("Expected a string or a collection, but was " + Describe(value));
        }

        internal static string Describe(object? value)
        {
            switch (value)
            {
                case null: return "null";
                case string s: return "\"" + s.Replace("\\", "\\\\", StringComparison.Ordinal).Replace("\"", "\\\"", StringComparison.Ordinal).Replace("\n", "\\n", StringComparison.Ordinal).Replace("\r", "\\r", StringComparison.Ordinal) + "\"";
                case char c: return "'" + c + "'";
                case float f: return f.ToString("R", CultureInfo.InvariantCulture) + "f";
                case double d: return d.ToString("R", CultureInfo.InvariantCulture);
                case IEnumerable items:
                {
                    var sb = new StringBuilder("< ");
                    int n = 0;
                    foreach (object? o in items)
                    {
                        if (n == 10) { sb.Append(", ..."); break; }
                        if (n++ > 0) sb.Append(", ");
                        sb.Append(Describe(o));
                    }
                    return sb.Append(n == 0 ? ">" : " >").ToString();
                }
                case IFormattable fmt: return fmt.ToString(null, CultureInfo.InvariantCulture);
                default: return value.ToString() ?? value.GetType().Name;
            }
        }
    }
}
