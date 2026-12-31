// source: own, manual 14 "Inspector attributes"
using System;

namespace Jage
{
    // Inspector attributes (manual 14, "Inspector attributes"): the schema generator writes them into the type's registration, the editor's
    // inspector lays the fields out by them. They change no layout, no save record and nothing a game reads at run time.

    /// <summary>Puts the field (or a [Button] method) into a titled box; members naming one box share it, placed where the first stands.</summary>
    [AttributeUsage(AttributeTargets.Field | AttributeTargets.Method, AllowMultiple = true, Inherited = false)]
    public sealed class GroupAttribute : Attribute
    {
        public GroupAttribute(string name) { Name = name; }
        /// <summary>the box's title, which also names it</summary>
        public string Name { get; }
    }

    /// <summary>Puts the field (or a [Button] method) into a foldout the user opens and closes; the state is kept per user.</summary>
    [AttributeUsage(AttributeTargets.Field | AttributeTargets.Method, AllowMultiple = true, Inherited = false)]
    public sealed class FoldoutAttribute : Attribute
    {
        public FoldoutAttribute(string name) { Name = name; }
        /// <summary>the foldout's title, which also names it</summary>
        public string Name { get; }
    }

    /// <summary>Puts the field (or a [Button] method) on one tab of a tab strip; the chosen tab is kept per user.</summary>
    [AttributeUsage(AttributeTargets.Field | AttributeTargets.Method, AllowMultiple = true, Inherited = false)]
    public sealed class TabAttribute : Attribute
    {
        public TabAttribute(string group, string tab) { Group = group; Tab = tab; }
        /// <summary>the tab strip's name: members naming one strip share it</summary>
        public string Group { get; }
        /// <summary>the tab's title</summary>
        public string Tab { get; }
    }

    /// <summary>Lays the fields (or [Button] methods) of one row side by side.</summary>
    [AttributeUsage(AttributeTargets.Field | AttributeTargets.Method, AllowMultiple = true, Inherited = false)]
    public sealed class RowAttribute : Attribute
    {
        public RowAttribute(string name) { Name = name; }
        /// <summary>the row's name: members naming one row share it</summary>
        public string Name { get; }
    }

    /// <summary>Moves the field in the inspector: lower orders first, declaration order among equal ones (0 when absent).</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class OrderAttribute : Attribute
    {
        public OrderAttribute(int order) { Order = order; }
        /// <summary>the place among the type's fields</summary>
        public int Order { get; }
    }

    /// <summary>Shows the field under another label than its name as words.</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class LabelAttribute : Attribute
    {
        public LabelAttribute(string text) { Text = text; }
        /// <summary>the label the inspector shows</summary>
        public string Text { get; }
    }

    /// <summary>Shows the field without a label, its value across the whole row.</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class HideLabelAttribute : Attribute { }

    /// <summary>A heading line above the field.</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class TitleAttribute : Attribute
    {
        public TitleAttribute(string text) { Text = text; }
        /// <summary>the heading's text</summary>
        public string Text { get; }
    }

    /// <summary>How an [Info] box reads: a note, a warning or an error.</summary>
    public enum InfoKind
    {
        /// <summary>a plain note</summary>
        Info = 0,
        /// <summary>a warning in the warning colour</summary>
        Warning = 1,
        /// <summary>an error in the error colour</summary>
        Error = 2,
    }

    /// <summary>A message box above the field.</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class InfoAttribute : Attribute
    {
        public InfoAttribute(string text, InfoKind kind = InfoKind.Info) { Text = text; Kind = kind; }
        /// <summary>the message</summary>
        public string Text { get; }
        /// <summary>how the box reads</summary>
        public InfoKind Kind { get; }
    }

    /// <summary>Shows the field's value without letting the inspector change it.</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class ReadOnlyAttribute : Attribute { }

    /// <summary>Condition members the inspector reads without any game code: <see cref="PlayMode"/> holds while the editor plays.</summary>
    public static class InspectorCondition
    {
        /// <summary>true while the editor is in play mode: [DisableIf(InspectorCondition.PlayMode)] locks a field while playing</summary>
        public const string PlayMode = "play";
    }

    /// <summary>Shows the field only while the condition holds: a bool field, a field equal to one of the values, a bool method or InspectorCondition.PlayMode. A method runs on an editor worker thread beside the play step and reads only its own value: no statics, no World, no Engine (World.Default throws there).</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class ShowIfAttribute : Attribute
    {
        public ShowIfAttribute(string member, params object[] values) { Member = member; Values = values; }
        /// <summary>the field or bool method of the same type, by nameof</summary>
        public string Member { get; }
        /// <summary>the values the field is compared with; none: the field is true, non-zero or set</summary>
        public object[] Values { get; }
    }

    /// <summary>Hides the field while the condition holds (as [ShowIf] reads it; a method reads only its own value).</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class HideIfAttribute : Attribute
    {
        public HideIfAttribute(string member, params object[] values) { Member = member; Values = values; }
        /// <summary>the field or bool method of the same type, by nameof</summary>
        public string Member { get; }
        /// <summary>the values the field is compared with; none: the field is true, non-zero or set</summary>
        public object[] Values { get; }
    }

    /// <summary>Lets the inspector change the field only while the condition holds (as [ShowIf] reads it; a method reads only its own value).</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class EnableIfAttribute : Attribute
    {
        public EnableIfAttribute(string member, params object[] values) { Member = member; Values = values; }
        /// <summary>the field or bool method of the same type, by nameof</summary>
        public string Member { get; }
        /// <summary>the values the field is compared with; none: the field is true, non-zero or set</summary>
        public object[] Values { get; }
    }

    /// <summary>Locks the field in the inspector while the condition holds (as [ShowIf] reads it; a method reads only its own value).</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class DisableIfAttribute : Attribute
    {
        public DisableIfAttribute(string member, params object[] values) { Member = member; Values = values; }
        /// <summary>the field or bool method of the same type, by nameof</summary>
        public string Member { get; }
        /// <summary>the values the field is compared with; none: the field is true, non-zero or set</summary>
        public object[] Values { get; }
    }

    /// <summary>Edits a list or fixed array of [SchemaStruct] values as a table: one row per element, one column per field.</summary>
    [AttributeUsage(AttributeTargets.Field, AllowMultiple = false, Inherited = false)]
    public sealed class TableAttribute : Attribute { }

    /// <summary>A button in the type's inspector that calls this method: an instance method changes the value (one undo step), a static one runs as it is; no parameters, returns void.</summary>
    [AttributeUsage(AttributeTargets.Method, AllowMultiple = false, Inherited = false)]
    public sealed class ButtonAttribute : Attribute
    {
        public ButtonAttribute(string label = "") { Label = label; }
        /// <summary>the button's text; empty: the method's name as words</summary>
        public string Label { get; }
    }

    /// <summary>Makes a [SchemaStruct] an editor panel: its fields and [Button] methods under the title, opened from the Window menu (`window.show panel=window:&lt;type&gt;`).</summary>
    [AttributeUsage(AttributeTargets.Struct, AllowMultiple = false, Inherited = false)]
    public sealed class InspectorWindowAttribute : Attribute
    {
        public InspectorWindowAttribute(string title) { Title = title; }
        /// <summary>the panel's title and its Window menu entry</summary>
        public string Title { get; }
    }
}

namespace Jage.Hosting
{
    /// <summary>The generated inspector method calls report a throw through this: the fault with its stack goes to the console and the call answers -1.</summary>
    public static class InspectorCalls
    {
        [ThreadStatic] private static int _conditions;

        /// <summary>true while this thread runs an inspector condition, which reads only its own value: World.Default throws there</summary>
        public static bool InCondition => _conditions != 0;

        /// <summary>marks the start of a generated condition call on this thread</summary>
        public static void EnterCondition() => _conditions++;

        /// <summary>marks the end of a generated condition call on this thread</summary>
        public static void LeaveCondition() => _conditions--;

        /// <summary>reports what the method threw and returns -1, the answer of a call that threw</summary>
        public static int Threw(string method, Exception e)
        {
            Fault.Report("inspector", method + " threw", e);
            return -1;
        }
    }
}
