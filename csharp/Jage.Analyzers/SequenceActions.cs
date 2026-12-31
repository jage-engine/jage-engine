using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using System.Text;
using System.Text.Json.Nodes;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace Jage.Analyzers
{
    public sealed partial class SchemaGenerator
    {
        private static readonly DiagnosticDescriptor ActionTarget = new("JAGE0014", "Invalid sequence action",
            "{0}: {1}", "Jage", DiagnosticSeverity.Error, true);

        private sealed class ActionModel
        {
            public string Name = "", Label = "", Declaration = "", Call = "";
            public Location? Location;
            public Diagnostic? Error;
        }

        private static string Quote(string text) => Microsoft.CodeAnalysis.CSharp.SymbolDisplay.FormatLiteral(text, true);

        private static ActionModel DescribeAction(GeneratorAttributeSyntaxContext c)
        {
            var method = (IMethodSymbol)c.TargetSymbol;
            var attr = c.Attributes[0];
            var kinds = c.SemanticModel.Compilation.GetTypeByMetadataName("Jage.Native.Kind");
            var action = new ActionModel
            {
                Label = method.ContainingType.Name + "." + method.Name,
                Location = ((MethodDeclarationSyntax)c.TargetNode).Identifier.GetLocation(),
                Name = attr.ConstructorArguments.FirstOrDefault().Value as string ?? ""
            };
            ActionModel Fail(string why)
            {
                action.Error = Diagnostic.Create(ActionTarget, action.Location, action.Label, why);
                return action;
            }
            if (string.IsNullOrWhiteSpace(action.Name)) return Fail("expected an action name");
            if (!method.IsStatic || method.IsAbstract || method.IsAsync || !method.ReturnsVoid || method.IsGenericMethod ||
                method.DeclaredAccessibility is not (Accessibility.Public or Accessibility.Internal))
                return Fail("expected a public or internal static void method");
            for (var t = method.ContainingType; t != null; t = t.ContainingType)
                if (t.IsGenericType || t.IsFileLocal || t.DeclaredAccessibility is not (Accessibility.Public or Accessibility.Internal))
                    return Fail("the declaring type must be non-generic and accessible");
            var parameters = new JsonArray();
            var arguments = new List<string>();
            var locals = new StringBuilder();
            foreach (var p in method.Parameters)
            {
                if (p.RefKind != RefKind.None) return Fail(p.Name + " must be passed by value");
                string type = p.Type.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
                if (p.Ordinal == 0 && type == "global::Jage.SequenceActionContext")
                {
                    arguments.Add("context");
                    continue;
                }
                var parameter = new JsonObject { ["name"] = p.Name };
                var (kindName, getter) = p.Type.SpecialType switch
                {
                    SpecialType.System_Boolean => ("Bool", "GetBoolean()"),
                    SpecialType.System_SByte => ("I8", "GetSByte()"),
                    SpecialType.System_Int16 => ("I16", "GetInt16()"),
                    SpecialType.System_Int32 => ("I32", "GetInt32()"),
                    SpecialType.System_Int64 => ("I64", "GetInt64()"),
                    SpecialType.System_Byte => ("U8", "GetByte()"),
                    SpecialType.System_UInt16 => ("U16", "GetUInt16()"),
                    SpecialType.System_UInt32 => ("U32", "GetUInt32()"),
                    SpecialType.System_UInt64 => ("U64", "GetUInt64()"),
                    SpecialType.System_Single => ("F32", "GetSingle()"),
                    SpecialType.System_Double => ("F64", "GetDouble()"),
                    SpecialType.System_String => ("StringId", "GetString()!"),
                    _ when p.Type.TypeKind == TypeKind.Enum => ("Enum", "GetString()"),
                    _ when type == "global::Jage.SequenceBindingName" => ("EntityRef", "GetString()!"),
                    _ when type == "global::Jage.AssetRef" => ("AssetRef", "GetString()!"),
                    _ => ("", "")
                };
                if (kindName.Length == 0) return Fail(p.Name + " cannot be a sequence parameter");
                var ordinal = kinds?.GetMembers(kindName).OfType<IFieldSymbol>().FirstOrDefault(f => f.HasConstantValue)?.ConstantValue;
                if (ordinal == null) return Fail("the Kind enum of the engine names no " + kindName);
                parameter["kind"] = System.Convert.ToInt32(ordinal, CultureInfo.InvariantCulture);
                string expr = "args.GetProperty(" + Quote(p.Name) + ")." + getter;
                if (kindName == "Enum")
                {
                    var choices = p.Type.GetMembers().OfType<IFieldSymbol>().Where(f => f.HasConstantValue).ToList();
                    if (choices.Count == 0) return Fail(p.Name + " needs a nonempty enum");
                    var entries = new JsonArray();
                    foreach (var item in choices) entries.Add(item.Name);
                    parameter["choices"] = entries;
                    expr += " switch { " + string.Join(", ", choices.Select(f => Quote(f.Name) + " => " + type + ".@" + f.Name)) + ", _ => default }";
                    if (p.HasExplicitDefaultValue)
                    {
                        var choice = choices.Find(f => Equals(f.ConstantValue, p.ExplicitDefaultValue));
                        if (choice == null) return Fail(p.Name + " needs a named default");
                        parameter["default"] = choice.Name;
                    }
                }
                else
                {
                    if (kindName == "EntityRef") expr = "new global::Jage.SequenceBindingName(" + expr + ")";
                    if (kindName == "AssetRef") expr = "new global::Jage.AssetRef { id = global::System.Convert.ToUInt64(" + expr + ", 16) }";
                    if (p.HasExplicitDefaultValue)
                    {
                        object? value = p.ExplicitDefaultValue;
                        if (value == null || value is float f && !float.IsFinite(f) || value is double d && !double.IsFinite(d))
                            return Fail(p.Name + " needs a representable default");
                        parameter["default"] = value is string s ? JsonValue.Create(s) : value is bool b ? JsonValue.Create(b) :
                            JsonNode.Parse(System.Convert.ToString(value, CultureInfo.InvariantCulture)!);
                    }
                }
                parameters.Add(parameter);
                string local = "__a" + p.Ordinal.ToString(CultureInfo.InvariantCulture);
                locals.Append("var ").Append(local).Append(" = ").Append(expr).Append("; ");
                arguments.Add(local);
            }
            bool Flag(string key) => attr.NamedArguments.Any(pair => pair.Key == key && pair.Value.Value is true);
            action.Declaration = new JsonObject { ["name"] = action.Name, ["parameters"] = parameters,
                ["always"] = Flag("Always"), ["simulation"] = Flag("Simulation"), ["span"] = Flag("Span") }.ToJsonString();
            action.Call = locals + "return context => " + method.ContainingType.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat) +
                ".@" + method.Name + "(" + string.Join(", ", arguments) + ");";
            return action;
        }

        private static void EmitActions(StringBuilder o, List<ActionModel> actions)
        {
            string table = "[" + string.Join(",", actions.Select(a => a.Declaration)) + "]";
            o.Append("        return global::Jage.Sequences.RegisterActions(").Append(Quote(table)).AppendLine(", BindAction);");
            o.AppendLine("    }");
            o.AppendLine("    private static global::System.Action<global::Jage.SequenceActionContext> BindAction(string name, global::System.Text.Json.JsonElement args) {");
            o.AppendLine("        switch (name) {");
            foreach (var action in actions)
                o.Append("            case ").Append(Quote(action.Name)).Append(": { ").Append(action.Call).AppendLine(" }");
            o.AppendLine("        }");
            o.AppendLine("        return null;");
        }
    }
}
