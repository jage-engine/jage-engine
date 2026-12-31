using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Threading.Tasks;
using Jage.Input;
using Jage.Native;
using Jage.UI;

namespace Jage.Framework;

public enum BackBehaviour { Pop, Ignore }
public enum BackAnswer { Default, Handled, Pop }

/// <summary>Declares a menu document by stable id and asset-relative markup path.</summary>
[AttributeUsage(AttributeTargets.Class, Inherited = false)]
public sealed class ScreenAttribute(string id, string markup) : Attribute
{
    public string Id => id;
    public string Markup => markup;
    public string[] Styles { get; set; } = [];
    public string DefaultFocus { get; set; } = "";
    public string InputContext { get; set; } = "";
    public BackBehaviour Back { get; set; }
    public bool Pauses { get; set; }
    public bool Overlay { get; set; }
    public bool Modal { get; set; }
    public bool AllowRemotePause { get; set; }

    internal string Manifest()
    {
        using var buffer = new MemoryStream();
        using (var json = new Utf8JsonWriter(buffer))
        {
            json.WriteStartObject();
            json.WriteString("format", "jage-menus");
            json.WriteNumber("version", 1);
            json.WriteStartArray("screens");
            json.WriteStartObject();
            json.WriteString("id", Id);
            json.WriteString("markup", Markup);
            json.WriteStartArray("styles");
            foreach (var style in Styles) json.WriteStringValue(style);
            json.WriteEndArray();
            json.WriteString("default_focus", DefaultFocus);
            json.WriteString("input_context", InputContext);
            json.WriteString("back", Back == BackBehaviour.Ignore ? "ignore" : "pop");
            json.WriteBoolean("pauses", Pauses);
            json.WriteBoolean("overlay", Overlay);
            json.WriteBoolean("modal", Modal);
            json.WriteBoolean("allow_remote_pause", AllowRemotePause);
            json.WriteEndObject();
            json.WriteEndArray();
            json.WriteEndObject();
        }
        return Encoding.UTF8.GetString(buffer.GetBuffer(), 0, (int)buffer.Length);
    }
}

/// <summary>One instance per open entry. The document is valid from OnCreate through OnExit.</summary>
public abstract class Screen
{
    public Document Document { get; internal set; } = null!;
    public Element Root => Document.Root;
    public T? Find<T>(string name) where T : Element => Root.Find<T>(name);
    public Button Button(string name) => Find<Button>(name) ?? throw new InvalidOperationException($"Missing menu button '{name}'");
    internal static string ActionId(InputAction action)
    {
        static string Encode(string name)
        {
            var id = new StringBuilder();
            foreach (char ch in name)
                if (char.IsAsciiLetterOrDigit(ch)) id.Append(ch);
                else id.Append('_').Append(((int)ch).ToString("x4", System.Globalization.CultureInfo.InvariantCulture));
            return id.ToString();
        }
        return $"jage-{Encode(action.Map.Name)}-{Encode(action.Name)}";
    }

    /// <summary>Add a prompt that tracks this action across device and binding changes.</summary>
    public InputPrompt AddHint(InputAction action, string label, Action? activate = null)
    {
        var hint = new InputPrompt { Name = ActionId(action) + "-hint", Text = label, Action = action };
        hint.AddClass("jage-hint");
        if (activate != null) hint.OnClick(_ => activate());
        Root.Find("jage-hints")!.Add(hint);
        return hint;
    }

    protected virtual void OnCreate() { }
    protected virtual void OnEnter(object? args) { }
    protected virtual void OnCovered() { }
    protected virtual void OnRevealed() { }
    protected virtual void OnExit() { }
    protected virtual Task EnterTransition() => Task.CompletedTask;
    protected virtual Task ExitTransition() => Task.CompletedTask;
    private Task? _transition;
    protected virtual BackAnswer OnBack() => BackAnswer.Default;

    internal BackAnswer Dispatch(MenuEvent kind, object? args)
    {
        switch (kind)
        {
            case MenuEvent.Created: OnCreate(); break;
            case MenuEvent.Enter: OnEnter(args); break;
            case MenuEvent.Covered: OnCovered(); break;
            case MenuEvent.Revealed: OnRevealed(); break;
            case MenuEvent.Exit: OnExit(); break;
            case MenuEvent.EnterTransition: _transition = EnterTransition(); goto case MenuEvent.TransitionPending;
            case MenuEvent.ExitTransition: _transition = ExitTransition(); goto case MenuEvent.TransitionPending;
            case MenuEvent.TransitionPending:
                if (_transition is { IsCompleted: false }) return BackAnswer.Handled;
                if (_transition?.Exception is { } problem) Log.Error("framework", $"Menu transition failed: {problem}");
                _transition = null;
                break;
            case MenuEvent.Back: return OnBack();
        }
        return BackAnswer.Default;
    }
}

internal enum MenuEvent : uint { Created, Enter, Covered, Revealed, Exit, Back, Changed, OpenFailed, EnterTransition, ExitTransition, TransitionPending, DialogAnswer, TextInputFallback }

public readonly struct MenuSetup
{
    public void Start<T>() where T : Screen, new() => Menus.Start<T>();
    public void PauseScreen<T>() where T : Screen, new() => Menus.PauseScreen<T>();
}

public static class MenuExtensions
{
    extension(GameSetup setup)
    {
        public MenuSetup Menus { get { global::Jage.Framework.Menus.Attach(setup.Unit); return default; } }
    }
}

/// <summary>The native stack of the bound project. Calls inside a callback run in order after the current operation.</summary>
public static unsafe partial class Menus
{
    private enum Op : uint { Attach, Register, Push, Replace, Pop, PopTo, Clear, Back, Depth, Honoured, Start, Pause, Detach, ShowDialog, SettingsPage, SetSound, ApplyTheme,
        RunBoot = 100, WatchController, PreviousCrash, OpenSave, OpenLoad, SubmitPayload, OpenCredits, FindAsset, RequestTextInput, ListenRows }
    private static readonly Dictionary<Type, string> Ids = new();
    private static readonly Dictionary<string, Func<Screen>> Factories = new(StringComparer.Ordinal);
    private static readonly Dictionary<ulong, Screen> Entries = new();
    private static readonly Dictionary<ulong, object> Arguments = new();
    private abstract class Reply(object? argument)
    {
        public readonly object? Argument = argument;
        public abstract void Finish();
    }

    private sealed class Reply<T>(object? argument) : Reply(argument)
    {
        public readonly TaskCompletionSource<T> Source = new();
        public bool Answered;
        public T Answer = default!;
        public override void Finish()
        {
            if (Answered) Source.TrySetResult(Answer);
            else Source.TrySetCanceled();
        }
    }

    private static readonly Dictionary<ulong, Action<int>> Dialogs = new();
    private static readonly Dictionary<ulong, Reply> Replies = new();
    private static readonly Queue<Reply> Closing = new();
    private static ulong _topHandle;
    private static readonly List<InputActionMap> Restore = new();
    private static bool _attached, _held;
    private static ulong _next;
    private static Unit? _owner;
    private static string? _top;
    public static event Action? Changed;
    /// <summary>Raised with the focused field name when a handheld native keyboard request falls back because the provider is unavailable.</summary>
    public static event Action<string>? TextInputFallback;
    public static List<InputActionMap> GameMaps { get; } = new();
    public static string? Top { get { Attach(); return _top; } }
    /// <summary>The managed instance on top, or null for a native screen or an empty stack.</summary>
    public static Screen? Current => Entries.GetValueOrDefault(_topHandle);
    public static int Depth => (int)Call(Op.Depth);
    public static bool IsOpen => Depth != 0;

    /// <summary>Apply the manifest theme once after loading a gameplay document. An absent theme leaves it unchanged.</summary>
    public static bool ApplyTheme(Document document) => document.IsValid && Call(Op.ApplyTheme, value: document.Id) != 0;

    public static bool PauseHonoured => Call(Op.Honoured) != 0;

    /// <summary>Requests native on-screen text input for the currently focused framework text field.</summary>
    public static PlatformResult RequestTextInput()
    {
        if (!_attached) Attach();
        if (!_attached) return PlatformResult.NotSupported;
        return (PlatformResult)Call(Op.RequestTextInput);
    }

    internal static void Attach(Unit? unit = null)
    {
        if (!_attached && Engine.Attached)
        {
            _attached = true;
            _attached = Engine.Api->menu_command((uint)Op.Attach, null, 0, 0, &Receive) != 0;
            if (_attached) Engine.Api->menu_command((uint)Op.ListenRows, null, 0, 1, null);
        }
        if (_attached && _owner == null && (unit ?? Unit.Creating) is Unit owner)
        {
            _owner = owner;
            owner.Releasing += Release;
        }
    }

    private static void Release()
    {
        BindingRows.WriteNow();
        BindingRows.Leave();
        if (_attached) Call(Op.Detach);
        Hold(false);
        _attached = false;
        _owner = null;
        _top = null;
        Changed = null;
        TextInputFallback = null;
        foreach (var item in Entries.Values) Document.Forget(item.Document);
        Entries.Clear();
        foreach (var view in Builtins.Values) Document.Forget(view);
        Builtins.Clear();
        Pages.Clear();
        var dialogs = Dialogs.Values.ToArray();
        Dialogs.Clear();
        foreach (var finish in dialogs) finish(-1);
        GameMaps.Clear();
        _bindingsPath = null;
        _bindingsText = "";
        _topHandle = 0;
        foreach (var reply in Replies.Values) reply.Finish();
        Replies.Clear();
        foreach (var value in Arguments.Values) if (value is Reply pending) pending.Finish();
        Arguments.Clear();
        Ids.Clear();
        Factories.Clear();
    }

    private static ulong Call(Op operation, string? text = null, ulong value = 0)
    {
        if (!_attached) Attach();
        if (!_attached) return 0;
        using var input = new Utf8(text, stackalloc byte[256]);
        return Engine.Api->menu_command((uint)operation, input.Ptr, input.Length, value, null);
    }

    /// <summary>Registers a factory during game setup. Generated game entries call this for attributed screens.</summary>
    public static void Register<T>(GameSetup setup) where T : Screen, new()
    {
        Attach(setup.Unit);
        _ = Id<T>();
    }

    private static string Id<T>() where T : Screen, new()
    {
        if (Ids.TryGetValue(typeof(T), out var known)) return known;
        var info = typeof(T).GetCustomAttribute<ScreenAttribute>() ?? throw new InvalidOperationException($"Missing Screen attribute on {typeof(T)}");
        if (Factories.ContainsKey(info.Id) || Call(Op.Register, info.Manifest()) == 0)
            throw new InvalidOperationException($"Cannot register screen '{info.Id}'. Check settings.framework, markup and duplicate ids.");
        Ids.Add(typeof(T), info.Id);
        Factories.Add(info.Id, static () => new T());
        return info.Id;
    }

    public static void Start<T>() where T : Screen, new() => Call(Op.Start, Id<T>());
    public static void PauseScreen<T>() where T : Screen, new() => Call(Op.Pause, Id<T>());
    public static bool Push<T>(object? args = null) where T : Screen, new() => Push(Id<T>(), args);
    public static bool Push(string id, object? args = null) => Open(Op.Push, id, args);

    /// <summary>Completes when the screen returns a value. Closing without an answer cancels the task.</summary>
    public static Task<TResult> Push<T, TResult>(object? args = null) where T : Screen, new()
    {
        var reply = new Reply<TResult>(args);
        if (!Open(Op.Push, Id<T>(), reply)) reply.Finish();
        return reply.Source.Task;
    }

    /// <summary>Answers the top screen only when its pending result has this type.</summary>
    public static bool Pop<TResult>(TResult result)
    {
        if (!Replies.TryGetValue(_topHandle, out var item) || item is not Reply<TResult> reply || reply.Answered) return false;
        reply.Answer = result;
        reply.Answered = true;
        return Call(Op.Pop) != 0;
    }

    public static bool Replace<T>(object? args = null, bool clear = false) where T : Screen, new() => Replace(Id<T>(), args, clear);
    public static bool Replace(string id, object? args = null, bool clear = false)
    {
        if (clear) Clear();
        return Open(Op.Replace, id, args);
    }
    public static void Pop() => Call(Op.Pop);
    public static bool PopTo<T>() where T : Screen, new() => PopTo(Id<T>());
    public static bool PopTo(string id) => Call(Op.PopTo, id) != 0;
    public static void Clear() => Call(Op.Clear);
    public static bool Back() => Call(Op.Back) != 0;

    private static bool Open(Op op, string id, object? args)
    {
        ulong token = 0;
        if (args != null) Arguments.Add(token = ++_next, args);
        if (Call(op, id, token) != 0) return true;
        Arguments.Remove(token);
        return false;
    }

    internal static bool OpenSettings(string group) => Call(Op.SettingsPage, group) != 0;
    internal static bool OpenCredits() => Call(Op.OpenCredits) != 0;
    // the asset at this project path, 0 without a warning when the project has none
    internal static AssetRef FindAsset(string path) => new() { id = Call(Op.FindAsset, path) };

    /// <summary>Set a project sound group by id. Use "none" for silence.</summary>
    public static class Sounds
    {
        public static string Move { set => Call(Op.SetSound, value, 0); }
        public static string Tick { set => Call(Op.SetSound, value, 1); }
        public static string Open { set => Call(Op.SetSound, value, 2); }
        public static string Back { set => Call(Op.SetSound, value, 3); }
        public static string Confirm { set => Call(Op.SetSound, value, 4); }
        public static string Error { set => Call(Op.SetSound, value, 5); }
    }

    /// <summary>All text arguments are localization keys. Back and timeout answer false.</summary>
    public static Task<bool> Confirm(string title, string body = "", string confirm = "jage.confirm",
        string cancel = "jage.cancel", bool destructive = false, int seconds = 0) =>
        Dialog(title, body, [confirm, cancel], 1, destructive, seconds, static index => index == 0);

    public static Task<bool> Message(string title, string body = "", string ok = "jage.ok") =>
        Dialog(title, body, [ok], -1, false, 0, static index => index == 0);

    /// <summary>Returns the zero-based answer or the cancel index on back, by default -1.</summary>
    public static Task<int> Choose(string title, string[] answers, string body = "", int cancel = -1,
        bool destructive = false, int seconds = 0) =>
        Dialog(title, body, answers, cancel, destructive, seconds, static index => index);

    // as Choose, with a title that is a text already
    internal static Task<int> Ask(string title, string[] answers, int cancel) =>
        Dialog(title, "", answers, cancel, false, 0, static index => index, titled: true);

    private static Task<T> Dialog<T>(string title, string body, string[] answers, int cancel, bool destructive,
        int seconds, Func<int, T> convert, bool titled = false)
    {
        using var buffer = new MemoryStream();
        using (var json = new Utf8JsonWriter(buffer))
        {
            json.WriteStartObject();
            json.WriteString("title", title);
            json.WriteString("body", body);
            json.WriteStartArray("answers");
            foreach (var option in answers) json.WriteStringValue(option);
            json.WriteEndArray();
            json.WriteNumber("cancel", cancel);
            json.WriteNumber("seconds", seconds);
            json.WriteBoolean("destructive", destructive);
            json.WriteBoolean("titled", titled);
            json.WriteEndObject();
        }
        var task = new TaskCompletionSource<T>();
        var token = ++_next;
        Dialogs.Add(token, index => task.TrySetResult(convert(index)));
        if (Call(Op.ShowDialog, Encoding.UTF8.GetString(buffer.GetBuffer(), 0, (int)buffer.Length), token) == 0)
        {
            Dialogs.Remove(token);
            task.TrySetCanceled();
        }
        return task.Task;
    }

    private static void Hold(bool held)
    {
        if (_held == held) return;
        _held = held;
        if (held)
        {
            foreach (var map in GameMaps)
                if (map.Enabled) { Restore.Add(map); map.Disable(); }
        }
        else
        {
            foreach (var map in Restore) map.Enable();
            Restore.Clear();
        }
    }

    [UnmanagedCallersOnly]
    private static int Receive(uint kind, byte* name, uint length, ulong handle, ulong args)
    {
        try
        {
            if (kind >= (uint)SaveEvent.Capture) return SaveCallback((SaveEvent)kind, name, length, handle);
            var evt = (MenuEvent)kind;
            if (evt == MenuEvent.Exit && Builtins.Remove(handle, out var view)) Document.Forget(view);
            if (evt == MenuEvent.DialogAnswer)
            {
                using var owner = new RunsAs(_owner);
                if (Dialogs.Remove(handle, out var answer)) answer((int)args - 1);
                return 0;
            }
            if (evt == MenuEvent.TextInputFallback)
            {
                using var owner = new RunsAs(_owner);
                TextInputFallback?.Invoke(length == 0 ? "" : Encoding.UTF8.GetString(name, (int)length));
                return 0;
            }
            if (evt == MenuEvent.Changed)
            {
                _top = length == 0 ? null : Encoding.UTF8.GetString(name, (int)length);
                _topHandle = handle;
                Hold(_top != null);
                using (new RunsAs(_owner)) BindingRows.Top(_top == null ? null : TopDocument);
                try { Changed?.Invoke(); }
                finally { while (Closing.TryDequeue(out var reply)) reply.Finish(); }
                return 0;
            }
            if (evt == MenuEvent.OpenFailed)
            {
                if (Arguments.Remove(args, out var failed) && failed is Reply pending) pending.Finish();
                return 0;
            }
            if (evt == MenuEvent.Created)
            {
                _topHandle = handle;
                if (Arguments.TryGetValue(args, out var value) && value is Reply response) Replies.Add(handle, response);
                _top = Encoding.UTF8.GetString(name, (int)length);
                Hold(true);
                if (!Factories.TryGetValue(_top, out var create)) return 0;
                var screen = create();
                screen.Document = new Document(handle, default, scene: false);
                Entries.Add(handle, screen);
            }
            if (evt == MenuEvent.Revealed)
            {
                _top = Encoding.UTF8.GetString(name, (int)length);
                _topHandle = handle;
            }
            if (evt == MenuEvent.Exit && Replies.Remove(handle, out var completion)) Closing.Enqueue(completion);
            object? argument = null;
            if (evt == MenuEvent.Enter && Arguments.Remove(args, out argument) && argument is Reply request)
                argument = request.Argument;
            if (!Entries.TryGetValue(handle, out var entry)) return 0;
            using var scope = new RunsAs(_owner);
            try { return (int)entry.Dispatch(evt, argument); }
            finally
            {
                if (evt == MenuEvent.Exit) { Entries.Remove(handle); Document.Forget(entry.Document); }
            }
        }
        catch (Exception error)
        {
            Log.Error("framework", $"Menu callback failed: {error}");
            return kind >= (uint)SaveEvent.Capture ? 0 : (int)BackAnswer.Handled;
        }
    }
}
