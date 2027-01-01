// __NAME__: a four-player online co-op game on JAGE (manual 39, "Template coop").
using Jage;
using Jage.Collections;
using Jage.Components;

[assembly: Game(typeof(__NAME__.Game))]

namespace __NAME__
{
    // A player's body as every client sees it: its seat (1 to 4: its colour and its voice row), its name, its ready mark and its radio.
    [Component("Coop.Player")]
    public partial struct CoopPlayer
    {
        [Replicated] public int seat;
        [Replicated] public FixedString32Bytes name;
        [Replicated] public bool ready;
        [Replicated] public bool radio;
        // the server's: the prop in its hands
        public EntityRef held;
    }

    // The input beside the character's: this tick's presses to pick up or drop and to throw, and the held radio key the others hear.
    [Component("Coop.Hands")]
    public partial struct Hands
    {
        public InputPress grab;
        public InputPress toss;
        public bool radio;
    }

    // A prop the server spawned on a PropSpot: 0 a crate, 1 a ball; the connection holding it, 0 for none; the server's: where it respawns.
    [Component("Coop.Prop")]
    public partial struct Prop
    {
        [Replicated] public int kind;
        [Replicated] public int holder;
        public Vec3 home;
    }

    // The scene's markers: where a prop of a kind lies and where the player of a seat starts.
    [Component("Coop.PropSpot")]
    public partial struct PropSpot
    {
        public int kind;
    }

    [Component("Coop.SpawnPoint")]
    public partial struct SpawnPoint
    {
        public int seat;
    }

    // The round, one ghost every client receives: started by the owner, the first connection the server admitted.
    [Component("Coop.Round")]
    public partial struct Round
    {
        [Replicated] public bool started;
        [Replicated] public int owner;
    }

    // What the local player wants this tick, written from the devices (or by a test) and sent as the body's inputs.
    [Component("Coop.Intent")]
    public partial struct Intent
    {
        public float x, y, yaw, pitch;
        public bool sprint, crouch, talk, radio;
        public uint jumps, grabs, tosses;
    }

    [Event("Coop.Hello", 1, Route = EventRoute.ClientToServer)]
    public partial struct Hello
    {
        public FixedString32Bytes name;
    }

    [Event("Coop.Ready", 1, Route = EventRoute.ClientToServer)]
    public partial struct ReadyChange
    {
        public bool ready;
    }

    // The owner's order: Coop.StartRound or Coop.BackToLobby.
    [Event("Coop.Order", 1, Route = EventRoute.ClientToServer)]
    public partial struct RoundOrder
    {
        public byte action;
    }

    public sealed class Game : IGame
    {
        public void Setup(GameSetup game)
        {
            PlayerName.Declare();
            NetInputs.Register<Hands>();
            NetWorlds.TickRate = Coop.TickRate;
            NetWorlds.SetInstaller(Coop.Install);
            game.Add(new BackdropSystem());
            game.Add(new PartySystem());
        }
    }
}
