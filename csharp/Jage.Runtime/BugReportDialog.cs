// source: own, manual 26 "Player and zone reports"
#if JAGE_ENGINE_SERVICES
using System;
using System.Runtime.InteropServices;
using Jage.Rendering;

namespace Jage.UI
{
    /// <summary>In-game report panel. Call Update during presentation and Close when leaving the menu.</summary>
    public sealed class BugReportDialog
    {
        private static readonly string[] Categories = { "Gameplay", "Graphics", "Audio", "Interface", "Other" };
        private ScreenCaptureRequest? capture;
        private RuntimeTexture? preview;
        private Document? document;
        private string scene = "";
        private Vec3 position;
        private Label status = null!;
        private Button send = null!;
        private byte[]? pixels;
        private int width, height;

        public TextField Description { get; private set; } = null!;
        public Dropdown Category { get; private set; } = null!;
        public Toggle IncludeScreenshot { get; private set; } = null!;
        public Toggle Consent { get; private set; } = null!;
        public string Receipt { get; private set; } = "";
        public bool Visible => document != null;

        /// <summary>Capture the scene before showing the form. A player without reporting consent cannot start a capture.</summary>
        public bool Open(string sceneName, Vec3 playerPosition)
        {
            if (Visible || capture != null || !Reports.Enabled) return false;
            scene = sceneName;
            position = playerPosition;
            Receipt = "";
            capture = Screen.Capture();
            return true;
        }

        /// <summary>Complete the capture, or present the form without a screenshot when the host has no frame.</summary>
        public void Update()
        {
            if (!Reports.Enabled) { if (Visible || capture != null) Close(); return; }
            if (capture == null || !capture.IsDone) return;
            pixels = capture.Bytes;
            width = capture.Width;
            height = capture.Height;
            capture = null;
            document = new Document
            {
                Panel = new PanelSettings { SortingOrder = 30000, ScaleWithScreen = true, ReferenceSize = new Vec2(800, 640),
                                            ScreenMatchMode = PanelScreenMatchMode.Shrink }
            };
            var root = document.Root;
            root.Style.BackgroundColor = new Color(0.02f, 0.03f, 0.05f, 0.8f);
            root.Style.JustifyContent = Justify.Center;
            root.Style.AlignItems = Align.Center;
            var panel = new Element { Name = "bug-report" };
            panel.Style.Width = 560;
            panel.Style.FlexDirection = FlexDirection.Column;
            panel.Style.PaddingLeft = panel.Style.PaddingRight = 24;
            panel.Style.PaddingTop = panel.Style.PaddingBottom = 20;
            panel.Style.BackgroundColor = new Color(0.1f, 0.13f, 0.18f);
            panel.Style.Color = Color.White;
            root.Add(panel);
            var heading = new Label("Report a problem");
            heading.Style.FontSize = 24;
            panel.Add(heading);
            Category = new Dropdown { Name = "category", Choices = Categories, Index = 0 };
            panel.Add(Category);
            panel.Add(new Label("What happened? Leave out names and contact details."));
            Description = new TextField { Name = "description", Multiline = true, MaxLength = 2000 };
            Description.Style.Height = 90;
            panel.Add(Description);
            IncludeScreenshot = new Toggle("Include this image (check for names and chat)");
            if (pixels != null)
            {
                preview = new RuntimeTexture(width, height, TextureFormat.RGBA8, false);
                preview.SetPixels32(MemoryMarshal.Cast<byte, Color32>(pixels.AsSpan()));
                preview.Apply();
                var image = new Image { Texture = preview, ScaleMode = ImageScale.Fit };
                image.Style.Height = 160;
                panel.Add(image);
                panel.Add(IncludeScreenshot);
            }
            Consent = new Toggle("I agree to send this report to the game operator in the EU.");
            var detail = new Label("Includes recent logs, system details, scene and position. Offline reports retry for up to 7 days.");
            detail.Style.WhiteSpace = WhiteSpace.Normal;
            panel.Add(detail);
            panel.Add(Consent);
            status = new Label("");
            panel.Add(status);
            var buttons = new Element();
            buttons.Style.FlexDirection = FlexDirection.Row;
            send = new Button(() => Submit()) { Text = "Send report" };
            send.SetEnabled(false);
            Description.OnValueChanged(_ => Refresh());
            Consent.OnValueChanged(_ => Refresh());
            buttons.Add(send);
            buttons.Add(new Button(Close) { Text = "Close" });
            panel.Add(buttons);
            Description.Focus();
        }

        private void Refresh() => send.SetEnabled(Receipt.Length == 0 && Consent.Value && !string.IsNullOrWhiteSpace(Description.Value));

        /// <summary>True once durable. The receipt identifies this report even if the connection drops.</summary>
        public bool Submit()
        {
            if (!Visible || Receipt.Length != 0 || !Consent.Value || string.IsNullOrWhiteSpace(Description.Value)) return false;
            int index = Category.Index;
            if ((uint)index >= Categories.Length) return false;
            bool attach = pixels != null && IncludeScreenshot.Value;
            Receipt = Reports.Submit(Categories[index], Description.Value, scene, position, Consent.Value,
                                     attach ? pixels : null, attach ? width : 0, attach ? height : 0);
            if (Receipt.Length == 0)
            {
                status.Text = "Unable to queue the report. Check consent and storage.";
                return false;
            }
            status.Text = "Queued. Receipt " + Receipt;
            send.SetEnabled(false);
            Description.SetEnabled(false);
            Category.SetEnabled(false);
            IncludeScreenshot.SetEnabled(false);
            Consent.SetEnabled(false);
            return true;
        }

        /// <summary>Dismiss the form and release its image.</summary>
        public void Close()
        {
            document?.Destroy();
            document = null;
            preview?.Destroy();
            preview = null;
            pixels = null;
            capture = null;
        }
    }
}
#endif
