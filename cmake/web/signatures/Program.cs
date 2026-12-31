// Adds the interpreter's managed-to-native wrapper of every unmanaged function pointer signature the assemblies call (calli), which the
// WebAssembly SDK's task writes only for P/Invokes: the engine's ABI table is reached through function pointers (manual 22, "C# in the browser").
// usage: JageWebSignatures <wasm_m2n_invoke.g.h from the task> <output header> <assembly>...
using System;
using System.Collections.Generic;
using System.Collections.Immutable;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Reflection.Emit;
using System.Reflection.Metadata;
using System.Reflection.Metadata.Ecma335;
using System.Reflection.PortableExecutable;
using System.Text;
using System.Text.RegularExpressions;

static class Program
{
    sealed class Assembly
    {
        public required PEReader Pe;
        public required MetadataReader Md;
    }

    static readonly Dictionary<string, Assembly> ByName = new();
    static readonly Dictionary<short, OpCode> OneByte = new(), TwoByte = new();

    static int Main(string[] args)
    {
        if (args.Length < 3) { Console.Error.WriteLine("usage: JageWebSignatures <task header> <output header> <assembly>..."); return 2; }
        foreach (var f in typeof(OpCodes).GetFields(BindingFlags.Public | BindingFlags.Static))
        {
            var op = (OpCode)f.GetValue(null)!;
            if (op.Size == 1) OneByte[op.Value] = op; else TwoByte[(short)(op.Value & 0xff)] = op;
        }
        foreach (var path in args.Skip(2))
        {
            var pe = new PEReader(File.OpenRead(path));
            if (!pe.HasMetadata) continue;
            var md = pe.GetMetadataReader();
            if (!md.IsAssembly) continue;
            ByName[md.GetString(md.GetAssemblyDefinition().Name)] = new Assembly { Pe = pe, Md = md };
        }
        var cookies = new SortedSet<string>(StringComparer.Ordinal);
        foreach (var a in ByName.Values) Scan(a, cookies);
        var header = File.ReadAllText(args[0]);
        var have = new HashSet<string>(Regex.Matches(header, "\\{\"([A-Z]+)\", wasm_invoke_[a-z]+\\}").Select(m => m.Groups[1].Value), StringComparer.Ordinal);
        var add = cookies.Where(c => !have.Contains(c)).ToList();
        int table = header.IndexOf("typedef struct {\n    const char* signature;", StringComparison.Ordinal);
        int open = header.IndexOf("static InterpToNative interp_to_native_invokes [] = {", StringComparison.Ordinal);
        int close = header.IndexOf("};", open, StringComparison.Ordinal);
        if (table < 0 || open < 0 || close < 0) { Console.Error.WriteLine("JageWebSignatures: " + args[0] + " has no table of the expected form"); return 1; }
        var wrappers = new StringBuilder();
        foreach (var c in add) wrappers.Append(Wrapper(c));
        var all = have.Concat(add).OrderBy(c => c, StringComparer.Ordinal).Select(c => "    {\"" + c + "\", wasm_invoke_" + c.ToLowerInvariant() + "}");
        var output = header.Substring(0, table) + wrappers + header.Substring(table, open - table) + "static InterpToNative interp_to_native_invokes [] = {\n"
                     + string.Join(",\n", all) + "\n" + header.Substring(close);
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(args[1]))!);
        if (!File.Exists(args[1]) || File.ReadAllText(args[1]) != output) File.WriteAllText(args[1], output);
        Console.WriteLine($"JageWebSignatures: {cookies.Count} function pointer signatures, {add.Count} added to the task's {have.Count}");
        return 0;
    }

    static void Scan(Assembly a, SortedSet<string> cookies)
    {
        var md = a.Md;
        foreach (var h in md.MethodDefinitions)
        {
            var m = md.GetMethodDefinition(h);
            if (m.RelativeVirtualAddress == 0) continue;
            var il = a.Pe.GetMethodBody(m.RelativeVirtualAddress).GetILBytes();
            if (il == null) continue;
            for (int i = 0; i < il.Length;)
            {
                OpCode op;
                if (il[i] == 0xFE) { op = TwoByte[il[i + 1]]; i += 2; } else { op = OneByte[il[i]]; i += 1; }
                if (op.Value == OpCodes.Calli.Value)
                {
                    var token = BitConverter.ToInt32(il, i);
                    var sigHandle = (StandaloneSignatureHandle)MetadataTokens.EntityHandle(token);
                    var blob = md.GetBlobReader(md.GetStandaloneSignature(sigHandle).Signature);
                    var header = blob.ReadSignatureHeader();
                    if (header.CallingConvention != SignatureCallingConvention.Default && header.CallingConvention != SignatureCallingConvention.VarArgs)
                    {
                        var reader = md.GetBlobReader(md.GetStandaloneSignature(sigHandle).Signature);
                        var sig = new SignatureDecoder<string, Assembly>(new Types(), md, a).DecodeMethodSignature(ref reader);
                        cookies.Add(Cookie(sig));
                    }
                }
                i += Operand(op, il, i);
            }
        }
    }

    // the cookie of mono_wasm_get_interp_to_native_trampoline: the return, then each parameter; a struct returned by value is a hidden pointer
    static string Cookie(MethodSignature<string> sig)
    {
        var sb = new StringBuilder();
        var ret = sig.ReturnType;
        if (ret == "S") sb.Append("VI"); else sb.Append(ret);
        foreach (var p in sig.ParameterTypes) sb.Append(p == "S" ? "I" : p);
        return sb.ToString();
    }

    // the task's own form of a wrapper: integers and 64-bit integers from the integer slots (a 64-bit one takes two), floats from the float slots
    static string Wrapper(string cookie)
    {
        static string CType(char c) => c switch { 'V' => "void", 'L' => "int64_t", 'F' => "float", 'D' => "double", _ => "int" };
        var name = cookie.ToLowerInvariant();
        var parameters = new List<string>();
        var arguments = new List<string>();
        int ints = 0, floats = 0;
        for (int i = 1; i < cookie.Length; ++i)
        {
            char c = cookie[i];
            parameters.Add(CType(c) + " arg_" + (i - 1));
            switch (c)
            {
                case 'L': arguments.Add($"mono_wasm_interp_method_args_get_larg (margs, {ints})"); ints += 2; break;
                case 'F': arguments.Add($"mono_wasm_interp_method_args_get_farg (margs, {floats})"); ++floats; break;
                case 'D': arguments.Add($"mono_wasm_interp_method_args_get_darg (margs, {floats})"); ++floats; break;
                default: arguments.Add($"mono_wasm_interp_method_args_get_iarg (margs, {ints})"); ++ints; break;
            }
        }
        var ret = CType(cookie[0]);
        var sb = new StringBuilder();
        sb.Append("static void\nwasm_invoke_").Append(name).Append(" (void *target_func, MonoInterpMethodArguments *margs)\n{\n");
        sb.Append("    typedef ").Append(ret).Append(" (*T)(").Append(parameters.Count == 0 ? "void" : string.Join(", ", parameters)).Append(");\n");
        sb.Append("    T func = (T)target_func;\n");
        var call = "func (" + string.Join(", ", arguments) + ")";
        if (ret == "void") sb.Append("    ").Append(call).Append(";\n");
        else
        {
            sb.Append("    ").Append(ret).Append(" res = ").Append(call).Append(";\n\n");
            sb.Append("    void *retval = mono_wasm_interp_method_args_get_retval (margs);\n");
            sb.Append("    *(").Append(ret).Append(" *)retval = res;\n");
        }
        sb.Append("}\n\n");
        return sb.ToString();
    }

    static int Operand(OpCode op, byte[] il, int at) => op.OperandType switch
    {
        OperandType.InlineNone => 0,
        OperandType.ShortInlineBrTarget or OperandType.ShortInlineI or OperandType.ShortInlineVar => 1,
        OperandType.InlineVar => 2,
        OperandType.InlineI8 or OperandType.InlineR => 8,
        OperandType.InlineSwitch => 4 + 4 * BitConverter.ToInt32(il, at),
        _ => 4,
    };

    // the C type class of a parameter as Mono's type_to_c sees it: I, L, F, D, V, or S for a struct that is no single scalar
    sealed class Types : ISignatureTypeProvider<string, Assembly>
    {
        public string GetPrimitiveType(PrimitiveTypeCode t) => t switch
        {
            PrimitiveTypeCode.Void => "V",
            PrimitiveTypeCode.Int64 or PrimitiveTypeCode.UInt64 => "L",
            PrimitiveTypeCode.Single => "F",
            PrimitiveTypeCode.Double => "D",
            _ => "I",
        };
        public string GetPointerType(string e) => "I";
        public string GetByReferenceType(string e) => "I";
        public string GetSZArrayType(string e) => "I";
        public string GetArrayType(string e, ArrayShape s) => "I";
        public string GetFunctionPointerType(MethodSignature<string> s) => "I";
        public string GetGenericInstantiation(string g, ImmutableArray<string> a) => g == "S" ? "S" : "I";
        public string GetGenericMethodParameter(Assembly c, int i) => "I";
        public string GetGenericTypeParameter(Assembly c, int i) => "I";
        public string GetModifiedType(string m, string u, bool r) => u;
        public string GetPinnedType(string e) => e;
        public string GetTypeFromSpecification(MetadataReader r, Assembly c, TypeSpecificationHandle h, byte k) => r.GetTypeSpecification(h).DecodeSignature(this, c);
        public string GetTypeFromDefinition(MetadataReader r, TypeDefinitionHandle h, byte k) => k == (byte)SignatureTypeKind.ValueType ? Struct(ByContext(r), h, 0) : "I";
        public string GetTypeFromReference(MetadataReader r, TypeReferenceHandle h, byte k)
        {
            if (k != (byte)SignatureTypeKind.ValueType) return "I";
            var tr = r.GetTypeReference(h);
            var name = r.GetString(tr.Name);
            var ns = r.GetString(tr.Namespace);
            foreach (var a in ByName.Values)
                foreach (var th in a.Md.TypeDefinitions)
                {
                    var td = a.Md.GetTypeDefinition(th);
                    if (a.Md.GetString(td.Name) == name && a.Md.GetString(td.Namespace) == ns && td.GetDeclaringType().IsNil) return Struct(a, th, 0);
                }
            return "S";
        }
    }

    static Assembly ByContext(MetadataReader r) => ByName.Values.First(a => a.Md == r);

    // an enum is its underlying type, a struct of one scalar field (recursively) is that scalar, any other struct is S
    static string Struct(Assembly a, TypeDefinitionHandle h, int depth)
    {
        var md = a.Md;
        var td = md.GetTypeDefinition(h);
        var instance = td.GetFields().Select(md.GetFieldDefinition).Where(f => (f.Attributes & FieldAttributes.Static) == 0).ToList();
        var baseName = td.BaseType.Kind == HandleKind.TypeReference ? md.GetString(md.GetTypeReference((TypeReferenceHandle)td.BaseType).Name) : "";
        if (baseName == "Enum") return instance.Count == 1 ? instance[0].DecodeSignature(new Types(), a) : "I";
        if (instance.Count != 1 || depth > 8) return "S";
        return instance[0].DecodeSignature(new Types(), a);
    }
}
