using System;
using System.IO;
using Jage;
using Jage.Animation;
using Jage.Testing;

namespace RunnerFixture
{
    // Clip files checked, retargeted and changed from C# (manual 32, "Contacts and carrying a clip")
    public class RunnerClipContacts
    {
        private static string Model => Environment.GetEnvironmentVariable("JAGE_TEST_MODEL") ?? throw new InvalidOperationException("JAGE_TEST_MODEL names no model");

        [Test]
        public void AClipIsCarriedOverMovedAndCheckedFromCSharp()
        {
            string output = Path.Combine(Path.GetTempPath(), $"clip-contacts-{Environment.ProcessId}.clip.json");
            try
            {
                ClipSolveReport carried = ClipContacts.Retarget(Model, Model, Model, output, "Idle");
                Expect.True(carried.Met, string.Join("; ", carried.NotKept));
                Expect.True(File.Exists(output));
                Expect.Equal(4, carried.After.Contacts.Count);
                Expect.Less(carried.After.Slip, 0.001f);
                byte[] before = File.ReadAllBytes(output);

                ClipSolveReport moved = ClipContacts.Solve(output, Model, output, new[] { new ContactMove("foot.L", 0.5f, new Vec3(0.05f, 0, 0)) });
                Expect.True(moved.Met, string.Join("; ", moved.NotKept));
                Expect.NotEqual(Convert.ToHexString(before), Convert.ToHexString(File.ReadAllBytes(output)));

                ClipCheck check = ClipContacts.Check(output, Model, "", Model, "Idle", Model);
                Expect.Less(check.Slip, 0.001f);
                Expect.Greater(check.Joints.Count, 10);
                Expect.Greater(check.FastestAgainstSource, 0f);

                InvalidOperationException refused = Expect.Throws<InvalidOperationException>(() => ClipContacts.Check(output + ".missing", Model));
                Expect.NotEmpty(refused.Message);
            }
            finally { File.Delete(output); }
        }
    }
}
