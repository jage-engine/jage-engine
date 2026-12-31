// source: own, manual 32 "Contacts and carrying a clip"
using System;
using System.Buffers;
using System.Collections.Generic;
using System.Globalization;
using System.Text;
using System.Text.Json;

namespace Jage.Animation
{
    /// <summary>One contact of a checked clip: which part, when, and how still it stands.</summary>
    /// <param name="Name">"foot.L heel", "hand.R", "hand.L on RightHand"</param>
    /// <param name="From">clip seconds it begins at</param>
    /// <param name="To">clip seconds it ends at; before From: over a loop's end</param>
    /// <param name="Slip">metres between the two farthest places the part has while it stands</param>
    /// <param name="Low">metres of its lowest place above the floor, below 0 in the floor</param>
    /// <param name="High">metres of its highest place above the floor</param>
    /// <param name="Off">metres a hand misses its grip by, 0 without a source</param>
    public readonly record struct ClipContact(string Name, float From, float To, float Slip, float Low, float High, float Off);

    /// <summary>The fastest turn of a joint in degrees a second and when it happens; Source: the same joint's in the source clip, 0 for none.</summary>
    public readonly record struct JointTurn(string Joint, float DegreesPerSecond, float At, float Source);

    /// <summary>What a clip does with its contacts (chapter 32, "Keep feet and hands in place"); lengths in metres.</summary>
    public sealed class ClipCheck
    {
        public float Slip { get; internal init; }
        public float BelowFloor { get; internal init; }
        public float AboveFloor { get; internal init; }
        public float GripOff { get; internal init; }
        /// <summary>the largest share of a joint's fastest turn in the source, 0 without a source</summary>
        public float FastestAgainstSource { get; internal init; }
        public string FastestJoint { get; internal init; } = "";
        public IReadOnlyList<ClipContact> Contacts { get; internal init; } = Array.Empty<ClipContact>();
        public IReadOnlyList<JointTurn> Joints { get; internal init; } = Array.Empty<JointTurn>();
    }

    /// <summary>A solved clip's figures before and after, and a sentence for each contact or joint it could not keep.</summary>
    public sealed class ClipSolveReport
    {
        public required ClipCheck Before { get; init; }
        public required ClipCheck After { get; init; }
        public IReadOnlyList<string> NotKept { get; internal init; } = Array.Empty<string>();
        public bool Met => NotKept.Count == 0;
    }

    /// <summary>A contact moved by metres: the limb ("foot.L", "hand.R") that stands at a clip time.</summary>
    public readonly record struct ContactMove(string Limb, float Time, Vec3 By);

    /// <summary>Clip files checked, carried to another body and changed with their contacts kept: a game's own tools and build steps. Files are full paths; each call computes until it is done.</summary>
    public static unsafe class ClipContacts
    {
        /// <summary>Foot slip, floor distance, the hands' miss and each joint's fastest turn. `clip` is a model or a .clip.json, `rig` the model or .avatar.json it is for.</summary>
        public static ClipCheck Check(string clip, string rig, string take = "", string source = "", string sourceTake = "", string sourceRig = "")
        {
            var args = new List<string> { "check", clip, rig };
            Add(args, "--clip", take); Add(args, "--source", source); Add(args, "--source-clip", sourceTake); Add(args, "--source-avatar", sourceRig);
            using JsonDocument answer = Ask(args);
            return Read(answer.RootElement);
        }

        /// <summary>Carries a clip of `sourceRig` over to `rig` and writes it to `output`; keepPlaces holds the steps at the source's metres.</summary>
        public static ClipSolveReport Retarget(string clip, string sourceRig, string rig, string output, string take = "", bool keepPlaces = false)
        {
            var args = new List<string> { "retarget", clip, rig, "--source-avatar", sourceRig, "--out", output, "--places", keepPlaces ? "kept" : "moved" };
            Add(args, "--clip", take);
            return Solved(args);
        }

        /// <summary>Changes a clip on its own body: moved contacts and a moved or turned end point, everything else keeps its place.</summary>
        public static ClipSolveReport Solve(string clip, string rig, string output, ReadOnlySpan<ContactMove> moves = default, Vec3 end = default, float endTurn = 0, string take = "")
        {
            var args = new List<string> { "solve", clip, rig, "--out", output };
            Add(args, "--clip", take);
            foreach (ContactMove m in moves) { args.Add("--move"); args.Add(m.Limb + ":" + Text(m.Time) + "=" + Text(m.By)); }
            if (end.x != 0 || end.y != 0 || end.z != 0) { args.Add("--end"); args.Add(Text(end)); }
            if (endTurn != 0) { args.Add("--end-turn"); args.Add(Text(endTurn)); }
            return Solved(args);
        }

        private static void Add(List<string> args, string name, string value) { if (value.Length != 0) { args.Add(name); args.Add(value); } }
        private static string Text(float v) => v.ToString("R", CultureInfo.InvariantCulture);
        private static string Text(Vec3 v) => Text(v.x) + "," + Text(v.y) + "," + Text(v.z);

        private static JsonDocument Ask(List<string> args)
        {
            if (!Engine.Attached) throw new InvalidOperationException("ClipContacts needs the engine: a tool, a test or a running game");
            var buffer = new ArrayBufferWriter<byte>();
            using (var json = new Utf8JsonWriter(buffer)) { json.WriteStartArray(); foreach (string a in args) json.WriteStringValue(a); json.WriteEndArray(); }
            byte* text = null;
            uint length;
            fixed (byte* request = buffer.WrittenSpan) length = Engine.Api->anim_clip_contacts(request, (uint)buffer.WrittenCount, &text);
            JsonDocument answer = JsonDocument.Parse(NativeText.Take(text, length));
            if (!answer.RootElement.TryGetProperty("error", out JsonElement error)) return answer;
            string why = error.GetString() ?? "";
            answer.Dispose();
            throw new InvalidOperationException(why);
        }

        private static ClipSolveReport Solved(List<string> args)
        {
            using JsonDocument answer = Ask(args);
            var left = new List<string>();
            foreach (JsonElement r in answer.RootElement.GetProperty("remarks").EnumerateArray()) left.Add(r.GetProperty("text").GetString() ?? "");
            return new ClipSolveReport { Before = Read(answer.RootElement.GetProperty("before")), After = Read(answer.RootElement.GetProperty("after")), NotKept = left };
        }

        private static float Number(JsonElement of, string name, float scale = 1) => of.TryGetProperty(name, out JsonElement v) ? (float)(v.GetDouble() * scale) : 0;
        private static ClipCheck Read(JsonElement c)
        {
            const float mm = 0.001f;
            var contacts = new List<ClipContact>();
            foreach (JsonElement k in c.GetProperty("contacts").EnumerateArray())
                contacts.Add(new ClipContact(k.GetProperty("contact").GetString() ?? "", Number(k, "from"), Number(k, "to"), Number(k, "slip_mm", mm), Number(k, "low_mm", mm), Number(k, "high_mm", mm), Number(k, "off_mm", mm)));
            var joints = new List<JointTurn>();
            foreach (JsonElement k in c.GetProperty("joints").EnumerateArray())
                joints.Add(new JointTurn(k.GetProperty("joint").GetString() ?? "", Number(k, "degrees_per_second"), Number(k, "at"), Number(k, "source_degrees_per_second")));
            return new ClipCheck
            {
                Slip = Number(c, "slip_mm", mm), BelowFloor = Number(c, "below_floor_mm", mm), AboveFloor = Number(c, "above_floor_mm", mm), GripOff = Number(c, "grip_off_mm", mm),
                FastestAgainstSource = Number(c, "fastest_against_source"), FastestJoint = c.TryGetProperty("fastest_joint", out JsonElement j) ? j.GetString() ?? "" : "",
                Contacts = contacts, Joints = joints,
            };
        }
    }
}
