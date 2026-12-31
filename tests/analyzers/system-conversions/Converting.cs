using System;
using Jage;

namespace Sample
{
    public sealed class Purse
    {
        public static readonly Purse Empty = new Purse();
        public static readonly Purse Full = new Purse();
    }

    // a value whose implicit operator hands out an existing reference: the conversion allocates nothing
    public readonly struct Gold
    {
        public readonly int Amount;
        public Gold(int amount) { Amount = amount; }
        public static implicit operator Purse(Gold g) => g.Amount == 0 ? Purse.Empty : Purse.Full;
        public static explicit operator Wallet(Gold g) => g.Amount == 0 ? Wallet.Empty : Wallet.Full;
        public static implicit operator Coins(Gold g) => new Coins(g.Amount);
    }

    public sealed class Wallet
    {
        public static readonly Wallet Empty = new Wallet();
        public static readonly Wallet Full = new Wallet();
    }

    // a value made by Gold's operator: the operator is a call, boxing its result is boxing
    public readonly struct Coins
    {
        public readonly int Count;
        public Coins(int count) { Count = count; }
    }

    public readonly struct Points
    {
        public readonly int Value;
        public Points(int value) { Value = value; }
    }

    public readonly struct Rank : IComparable<Rank>
    {
        public readonly int Value;
        public Rank(int value) { Value = value; }
        public int CompareTo(Rank other) => Value.CompareTo(other.Value);
        public int Twice() => Value * 2;
    }

    public sealed class Converting : ISystem
    {
        int ticks;
        public Purse Held = Purse.Empty;
        public object Boxed = Purse.Empty;
        public IComparable<Rank>? Compared;
        public Func<int>? Doubler;
        public Wallet Carried = Wallet.Empty;
        public object CoinsBoxed = Purse.Empty;
        public object MaybeBoxed = Purse.Empty;
        public void Declare(SystemBuilder b) => b.Name("Sample.Converting").Group(SystemGroup.Simulation);
        public void OnCreate(World w) { }

        public void OnUpdate(ref SystemContext ctx)
        {
            ++ticks;
            Held = new Gold(ticks % 2);
            Boxed = new Points(ticks);
            Compared = new Rank(ticks);
            Doubler = new Rank(ticks).Twice;
            Carried = (Wallet)new Gold(ticks % 3);
            CoinsBoxed = (Coins)new Gold(ticks);
            int? maybe = ticks;
            MaybeBoxed = maybe;
        }
    }
}
