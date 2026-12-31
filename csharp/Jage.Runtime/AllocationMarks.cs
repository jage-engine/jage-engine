// source: own, manual 22 "Allocation analyser"
using System;

namespace Jage
{
    /// <summary>Ends a per-frame call path at an event boundary. A reason is required.</summary>
    [AttributeUsage(AttributeTargets.Method | AttributeTargets.Constructor | AttributeTargets.Property, Inherited = false)]
    public sealed class PerEventAttribute : Attribute
    {
        public PerEventAttribute(string reason) { Reason = reason; }
        public string Reason { get; }
    }

    /// <summary>Runs when the associated event occurs.</summary>
    [AttributeUsage(AttributeTargets.Parameter | AttributeTargets.Event, Inherited = false)]
    public sealed class CalledPerEventAttribute : Attribute { }

    /// <summary>Runs once per frame or tick while registered.</summary>
    [AttributeUsage(AttributeTargets.Parameter | AttributeTargets.Event, Inherited = false)]
    public sealed class CalledPerFrameAttribute : Attribute { }

    /// <summary>Runs during the call that accepts the delegate.</summary>
    [AttributeUsage(AttributeTargets.Parameter | AttributeTargets.Event, Inherited = false)]
    public sealed class CalledInlineAttribute : Attribute { }
}
