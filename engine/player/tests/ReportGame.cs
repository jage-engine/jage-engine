using System;
using System.Threading;
using Jage;
#if !JAGE_SERVER
using Jage.UI;
#endif

[assembly: Game(typeof(ReportGame))]

public sealed class ReportGame : IGame, ISystem
{
    private string mode = "";
    private int frames;
#if !JAGE_SERVER
    private BugReportDialog? dialog;
#endif

    public void Setup(GameSetup game)
    {
        mode = Environment.GetEnvironmentVariable("JAGE_TEST_MODE") ?? "";
        game.Add(this);
#if !JAGE_SERVER
        Log.Info("probe", "before-consent");
        string endpoint = Environment.GetEnvironmentVariable("JAGE_TEST_URL") ?? "";
        if (Reports.Configure(endpoint, selfHostedEu: mode != "unsafe", consent: mode != "deny") == (mode == "unsafe"))
            Log.Error("probe", "configuration refused");
#endif
    }

    public void Declare(SystemBuilder b) => b.Name("ReportGame.Tick").Doc("drives the report dialog");

    public void OnUpdate(ref SystemContext ctx) => Drive();

    private void Drive()
    {
        ++frames;
#if JAGE_SERVER
        if (mode == "stall")
        {
            if (frames <= 4) Thread.Sleep(400);
            if (frames == 5)
            {
                Log.Error("probe", "begin pause");
                Thread.Sleep(2200);
            }
            return;
        }
        if (frames != 1) return;
        if (mode == "die") Environment.Exit(17);
        if (mode == "errors")
        {
            for (int i = 0; i < 80; ++i) Log.Error("probe", "duplicate user=PrivateName");
            for (int i = 0; i < 35; ++i) Log.Error("probe", "failure" + i);
            Thread.Sleep(1500);
        }
#else
        if (frames == 1)
        {
            if (mode == "resume") { Thread.Sleep(500); return; }
            if (mode == "full")
            {
                for (int i = 0; i != 9; ++i)
                    Reports.Submit("Other", "Queue test " + i, "gate", default, confirmed: true);
                Thread.Sleep(400);
                return;
            }
            for (int i = 0; i <= 200; ++i) Log.Info("probe", "entry-" + i + " user=PrivateName");
            if (mode == "dialog")
            {
                dialog = new BugReportDialog();
                dialog.Open("harbour", new Vec3(1, 2, 3));
            }
            else
            {
                Reports.Submit("Gameplay", "Stuck token=ABCDEF", "harbour", new Vec3(1, 2, 3), confirmed: mode != "cancel");
                Thread.Sleep(mode == "retry" ? 2800 : 350);
            }
        }
        if (dialog == null) return;
        dialog.Update();
        if (!dialog.Visible) return;
        dialog.Description.Value = "Stuck user=PrivateName";
        dialog.Category.Index = 1;
        dialog.IncludeScreenshot.Value = true;
        if (dialog.Submit()) Log.Error("probe", "missing consent accepted");
        dialog.Consent.Value = true;
        if (!dialog.Submit()) Log.Error("probe", "submission failed");
        dialog.Close();
        dialog = null;
        Thread.Sleep(500);
#endif
    }
}
