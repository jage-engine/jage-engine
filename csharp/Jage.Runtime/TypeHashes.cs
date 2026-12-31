// source: eastlake2026, own, manual 22 "Where a component is declared"
using System;
using System.Reflection;
using System.Text;

namespace Jage
{
    /// <summary>A schema type's hash from its attributes only, which trimming and NativeAOT keep (manual chapter 22).</summary>
    public static class TypeHashes
    {
        public static ulong Of(Type type)
        {
            string? name = type.GetCustomAttribute<ComponentAttribute>()?.Name ?? type.GetCustomAttribute<EventAttribute>()?.Name
                ?? type.GetCustomAttribute<SchemaStructAttribute>()?.Name ?? type.GetCustomAttribute<SchemaEnumAttribute>()?.Name;
            bool attributed = type.IsDefined(typeof(ComponentAttribute)) || type.IsDefined(typeof(EventAttribute)) || type.IsDefined(typeof(SchemaStructAttribute)) || type.IsDefined(typeof(SchemaEnumAttribute));
            if (attributed) return Fnv(string.IsNullOrEmpty(name) ? type.Name : name);
            if (type.GetCustomAttribute<SchemaAttribute>() is { Hash: not 0 } engine) return engine.Hash;
            throw new ArgumentException(type.FullName + " is no JAGE schema type (it has no schema attribute)", nameof(type));
        }

        private static ulong Fnv(string s)
        {
            ulong h = 14695981039346656037UL;
            foreach (byte b in Encoding.UTF8.GetBytes(s)) { h ^= b; h *= 1099511628211UL; }
            return h;
        }
    }
}
