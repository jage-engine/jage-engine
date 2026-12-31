// The stand-in's callbacks: Callback<T> is left without its trimming annotation, as the package ships it, so the probe script's patch is what makes it publish.
using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.InteropServices;

namespace Steamworks
{
    // The number a callback struct is dispatched under; read by reflection, so trimming has to keep it on the struct.
    [AttributeUsage(AttributeTargets.Struct)]
    internal sealed class CallbackNumberAttribute : Attribute
    {
        internal readonly int Number;
        public CallbackNumberAttribute(int number) => Number = number;
    }

    internal interface IReceiver
    {
        int Number { get; }
        void Take(IntPtr payload);
    }

    internal static unsafe class CallbackDispatcher
    {
        private static readonly List<IReceiver> Receivers = new List<IReceiver>();
        private static bool _running;

        internal static void Start()
        {
            if (_running) return;
            Flat.TakeDispatch();
            _running = true;
        }

        internal static void Stop() => _running = false;

        internal static void Add(IReceiver receiver) => Receivers.Add(receiver);

        internal static void Remove(IReceiver receiver) => Receivers.Remove(receiver);

        internal static int NumberOf(Type payload)
        {
            CallbackNumberAttribute mark = payload.GetCustomAttribute<CallbackNumberAttribute>();
            if (mark == null) throw new ArgumentException(payload.Name + " carries no callback number");
            return mark.Number;
        }

        internal static void Deliver()
        {
            if (!_running) throw new InvalidOperationException("SteamAPI.RunCallbacks before SteamAPI.InitEx succeeded");
            int pipe = Flat.Pipe();
            Flat.Pump(pipe);
            Flat.Message message;
            while (Flat.Next(pipe, &message) != 0)
            {
                try
                {
                    // a receiver may remove itself while it is called
                    for (int i = Receivers.Count - 1; i >= 0; --i)
                        if (i < Receivers.Count && Receivers[i].Number == message.Number) Receivers[i].Take(message.Payload);
                }
                finally
                {
                    Flat.Release(pipe);
                }
            }
        }
    }

    public sealed class Callback<T> : IReceiver, IDisposable
    {
        private readonly Action<T> _handler;
        private readonly int _number;
        private bool _listening;

        private Callback(Action<T> handler)
        {
            _handler = handler ?? throw new ArgumentNullException(nameof(handler));
            _number = CallbackDispatcher.NumberOf(typeof(T));
            CallbackDispatcher.Add(this);
            _listening = true;
        }

        public static Callback<T> Create(Action<T> handler) => new Callback<T>(handler);

        int IReceiver.Number => _number;

        void IReceiver.Take(IntPtr payload) => _handler(Marshal.PtrToStructure<T>(payload));

        public void Dispose()
        {
            if (!_listening) return;
            _listening = false;
            CallbackDispatcher.Remove(this);
        }
    }
}
