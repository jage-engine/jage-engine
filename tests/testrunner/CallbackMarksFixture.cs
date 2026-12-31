// Every public delegate parameter and event of Jage.Runtime says how the engine calls it (manual 22, "Allocation analysis").
using System;
using System.Collections.Generic;
using System.Linq;
using System.Reflection;
using Jage;
using Jage.Testing;

namespace RunnerFixture
{
    public class RunnerPassingCallbackMarks
    {
        private static readonly Type[] Marks = { typeof(CalledPerEventAttribute), typeof(CalledPerFrameAttribute), typeof(CalledInlineAttribute) };

        private static int MarksOn(ICustomAttributeProvider p) => Marks.Count(m => p.IsDefined(m, false));

        [Test]
        public void EveryDelegateParameterAndEventCarriesOneCallMark()
        {
            const BindingFlags all = BindingFlags.Public | BindingFlags.Instance | BindingFlags.Static | BindingFlags.DeclaredOnly;
            var missing = new List<string>();
            int parameters = 0, events = 0;
            foreach (var type in typeof(PerEventAttribute).Assembly.GetExportedTypes().Where(t => !typeof(Delegate).IsAssignableFrom(t)))
            {
                var members = type.GetMethods(all).Cast<MethodBase>().Concat(type.GetConstructors(BindingFlags.Public | BindingFlags.Instance));
                foreach (var method in members)
                {
                    // an event's add and remove take the handler: the event carries the mark
                    if (method.IsSpecialName && (method.Name.StartsWith("add_", StringComparison.Ordinal) || method.Name.StartsWith("remove_", StringComparison.Ordinal))) continue;
                    foreach (var p in method.GetParameters().Where(p => typeof(Delegate).IsAssignableFrom(p.ParameterType)))
                    {
                        ++parameters;
                        if (MarksOn(p) != 1) missing.Add(type.FullName + "." + method.Name + "(" + p.Name + ")");
                    }
                }
                foreach (var e in type.GetEvents(all))
                {
                    ++events;
                    if (MarksOn(e) != 1) missing.Add(type.FullName + "." + e.Name + " (event)");
                }
            }
            Console.WriteLine("    " + parameters + " delegate parameters and " + events + " events of Jage.Runtime checked");
            Expect.True(missing.Count == 0, "without exactly one of CalledPerEvent, CalledPerFrame, CalledInline: " + string.Join(", ", missing));
            Expect.True(parameters > 50 && events > 20, "the surface's callbacks were not found: " + parameters + " parameters, " + events + " events");
        }
    }
}
