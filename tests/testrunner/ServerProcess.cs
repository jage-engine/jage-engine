// What a process without the engine services answers about itself, and the ticket gate that rests on it; cli.server_profile runs the
// Headless cases with batch mode on and the Windowed one with it off, each in a process of the server profile's binary.
using System;
using System.IO;
using System.Security.Cryptography;
using System.Text.RegularExpressions;
using Jage;
using Jage.Components;
using Jage.Testing;

namespace RunnerFixture
{
    public sealed class ServerProcess
    {
        private const string Endpoint = "udp://127.0.0.1:7800";
        private static readonly NetTicket Claims = new() { account = 7, character = 42 };

        [Test]
        public void HeadlessReadsBatchMode() => Expect.True(Application.IsBatchMode);

        [Test]
        public void HeadlessIssuesWithTheProcessKey()
        {
            string? ticket = Sessions.IssueTicket(Endpoint, Claims);
            Expect.NotNull(ticket);
            Expect.Equal(1024, Convert.FromBase64String(ticket).Length);
        }

        [Test]
        public void HeadlessAnswersForItself()
        {
            Expect.False(Application.IsEditor);
            Expect.False(Application.IsDebugBuild);  // a release build, run by no player
            Expect.Equal(OperatingSystem.IsWindows() ? PlatformKind.Windows : OperatingSystem.IsMacOS() ? PlatformKind.MacOS : PlatformKind.Linux, Application.Platform);
            Expect.NotEmpty(Application.EngineVersion);
            Expect.True(Path.IsPathRooted(Application.DataPath) && Directory.Exists(Application.DataPath));
            Expect.Contains("--batch-mode", Application.CommandLineArgs);
            Expect.Equal(-1, Application.TargetFrameRate);
            // a game that waits for either would wait for ever
            Expect.True(Application.PipelinesReady);
            Expect.Equal(1f, Application.WorldLoadProgress);
        }

        [Test]
        public void WindowedRefusesTheProcessKey()
        {
            Expect.False(Application.IsBatchMode);
            LogExpect.Message(Severity.Error, new Regex("^IssueTicket: a shipped client holds no token key and issues no tickets"));
            Expect.Null(Sessions.IssueTicket(Endpoint, Claims));
            Expect.NotNull(Sessions.IssueTicket(Endpoint, Claims, RandomNumberGenerator.GetBytes(32), 1));
        }
    }
}
