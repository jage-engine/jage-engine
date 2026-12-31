using System;
using Jage.UI;

namespace Jage.Framework;

public enum LobbyAction { Host, Find, Join, Invite, Ready, Start, Leave }
public readonly record struct LobbyResult(ulong Id, string Name, int Players, int Limit);
public readonly record struct LobbyMember(ulong Id, string Name, bool Ready);

/// <summary>Two optional screens. The game supplies its provider and refreshed membership.</summary>
public sealed class LobbyMenus
{
    public Action<LobbyAction, ulong>? Action { get; set; }
    /// <summary>False hides Find games and its results, for a party that can only host.</summary>
    public bool Finding { get => finding; set { finding = value; Refresh(); } }
    private bool finding = true;
    /// <summary>True adds an address and a join code to the entrance, for a party whose games let players in by code. Address and Code hold what was typed; Join comes with the id 0 while an address is.</summary>
    public bool Codes { get => codes; set { codes = value; Refresh(); } }
    private bool codes;
    public string Code { get => code; set { code = value ?? ""; Refresh(); } }
    private string code = "";
    public string Address { get => address; set { address = value ?? ""; Refresh(); } }
    private string address = "";
    /// <summary>Lines above the members of the room, such as the game's name and its join code; empty for none.</summary>
    public string Invitation { get => invitation; set { invitation = value ?? ""; Refresh(); } }
    private string invitation = "";
    private LobbyResult[] results = [];
    private int selected;
    private LobbyMember[] members = [];
    private ulong self, owner;
    private bool inRoom;
    private string status = "";

    public bool Open() => inRoom ? Menus.Push<RoomScreen>(this) : Menus.Push<Entrance>(this);
    public bool Visible => Menus.Current is Page p && p.Party == this;
    public void Close() { if (Visible) Menus.Pop(); }

    /// <summary>The games to choose from; the chosen one stays chosen while it is among them.</summary>
    public void Results(LobbyResult[] rooms)
    {
        ulong chosen = selected < results.Length ? results[selected].Id : 0;
        results = rooms;
        selected = Math.Max(0, Array.FindIndex(rooms, r => r.Id == chosen));
        status = rooms.Length == 0 ? "empty" : "";
        Refresh();
    }

    public void Status(string term)
    {
        status = term;
        Refresh();
    }

    public void Room(ulong local, ulong host, LobbyMember[] players)
    {
        self = local;
        owner = host;
        members = players;
        if (!inRoom)
        {
            inRoom = true;
            status = "";
            if (Visible) Menus.Replace<RoomScreen>(this);
        }
        Refresh();
    }

    public void Left()
    {
        inRoom = false;
        members = [];
        status = "";
        invitation = "";
        if (Visible && Menus.Current is RoomScreen) Menus.Replace<Entrance>(this);
    }

    private void Refresh()
    {
        if (Menus.Current is Page p && p.Party == this) p.Draw();
    }

    private static string Text(string key) => LocalizationManager.Current.Localize("jage.lobby." + key);
    private void Pick(int delta)
    {
        if (results.Length == 0) return;
        selected = (selected + results.Length + delta) % results.Length;
        address = "";
        Refresh();
    }

    public abstract class Page : Screen
    {
        internal LobbyMenus Party { get; private set; } = null!;
        internal abstract void Draw();
        protected override void OnEnter(object? args)
        {
            Party = (LobbyMenus)args!;
            Draw();
        }
        protected override void OnRevealed() => Draw();
        protected void Send(LobbyAction action, ulong id = 0) => Party.Action?.Invoke(action, id);
        protected void StatusLine() => Find<Label>("status")!.Text = Party.status.Length == 0 ? "" : Text(Party.status);
    }

    [ScreenAttribute("jage.lobby", "ui/menus/lobby.xml", DefaultFocus = "host")]
    public sealed class Entrance : Page
    {
        protected override void OnCreate()
        {
            Button("host").Clicked += () => Send(LobbyAction.Host);
            Button("find").Clicked += () => { Party.Address = ""; Send(LobbyAction.Find); };
            Button("previous").Clicked += () => Party.Pick(-1);
            Button("next").Clicked += () => Party.Pick(1);
            Button("join").Clicked += Join;
            Button("back").Clicked += Menus.Pop;
            Field("address").OnValueChanged(e => Party.Address = e.Value);
            Field("code").OnValueChanged(e => Party.Code = e.Value);
            Field("code").OnSubmit(_ => Join());
        }
        private TextField Field(string name) => Find<TextField>(name)!;
        private bool Typed => Party.codes && !string.IsNullOrWhiteSpace(Party.address);
        private void Join()
        {
            if (Typed) Send(LobbyAction.Join);
            else if (Party.results.Length != 0) Send(LobbyAction.Join, Party.results[Party.selected].Id);
        }
        private void Write(string name, string text)
        {
            var field = Field(name);
            if (field.Value != text) field.SetValueWithoutNotify(text);
        }
        private static readonly string[] FindRows = ["find", "selection", "previous", "next", "join"], CodeRows = ["by-address", "by-code"];
        internal override void Draw()
        {
            var shown = Party.finding ? Jage.UI.Display.Flex : Jage.UI.Display.None;
            foreach (var row in FindRows) Find<Jage.UI.Element>(row)!.Style.Display = shown;
            foreach (var row in CodeRows) Find<Jage.UI.Element>(row)!.Style.Display = Party.codes ? shown : Jage.UI.Display.None;
            Write("address", Party.address);
            Write("code", Party.code);
            var rooms = Party.results;
            Button("join").SetEnabled(Typed || rooms.Length > 0);
            Button("previous").SetEnabled(rooms.Length > 1);
            Button("next").SetEnabled(rooms.Length > 1);
            var room = rooms.Length == 0 ? default : rooms[Party.selected];
            var name = string.IsNullOrWhiteSpace(room.Name) ? Text("room") : room.Name;
            Find<Label>("selection")!.Text = Typed || rooms.Length == 0 ? "" : room.Limit == 0 ? name : $"{name} ({room.Players}/{room.Limit})";
            StatusLine();
        }
    }

    [ScreenAttribute("jage.lobby.room", "ui/menus/lobby-room.xml", DefaultFocus = "ready")]
    public sealed class RoomScreen : Page
    {
        protected override void OnCreate()
        {
            Button("invite").Clicked += () => Send(LobbyAction.Invite);
            Button("ready").Clicked += () => Send(LobbyAction.Ready);
            Button("start").Clicked += () => Send(LobbyAction.Start);
            Button("leave").Clicked += () => Send(LobbyAction.Leave);
        }
        protected override BackAnswer OnBack() { Send(LobbyAction.Leave); return BackAnswer.Handled; }
        internal override void Draw()
        {
            bool all = Party.members.Length > 0;
            bool ready = false;
            var rows = new System.Text.StringBuilder();
            foreach (var m in Party.members)
            {
                if (rows.Length > 0) rows.AppendLine();
                rows.Append(m.Name);
                if (m.Id == Party.owner) rows.Append(" (").Append(Text("owner")).Append(')');
                rows.Append("  ").Append(Text(m.Ready ? "ready" : "waiting"));
                if (m.Id == Party.self) ready = m.Ready;
                all &= m.Ready;
            }
            var invitation = Find<Label>("invitation")!;
            invitation.Text = Party.invitation;
            invitation.Style.Display = Party.invitation.Length > 0 ? Jage.UI.Display.Flex : Jage.UI.Display.None;
            Find<Label>("members")!.Text = rows.ToString();
            Button("ready").Text = Text(ready ? "unready" : "ready");
            Button("start").SetEnabled(Party.self == Party.owner && all);
            StatusLine();
        }
    }
}
