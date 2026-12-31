// source: own, manual 22 "Module services"
using System;
using Jage.Native;

namespace Jage
{
    /// <summary>Calls into the engine modules of this build by the name of their service (chapter 22).</summary>
    public static unsafe class ModuleServices
    {
        /// <summary>One request and its JSON answer; world is null for a service of the process. A service this build lacks answers {"ok": false} with the reason in "error".</summary>
        public static string Request(World? world, string service, string json)
        {
            ArgumentNullException.ThrowIfNull(service);
            ArgumentNullException.ThrowIfNull(json);
            if (!Engine.Attached) return "{\"ok\": false, \"error\": \"no engine\"}";
            JageWorld* w = world is { } of ? of.Checked : null;
            byte* data = null;
            using var s = new Utf8(service, stackalloc byte[64]);
            using var r = new Utf8(json, stackalloc byte[1024]);
            uint n = Engine.Api->module_request_snapshot(w, s.Ptr, s.Length, r.Ptr, r.Length, &data);
            string answer = NativeText.Take(data, n);
            return answer.Length > 0 ? answer : "{\"ok\": false, \"error\": \"the service gave no answer\"}";
        }
    }
}
