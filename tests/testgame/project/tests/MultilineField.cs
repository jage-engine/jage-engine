using Jage;
using Jage.Input;
using Jage.Testing;
using Jage.UI;

public sealed class MultilineField
{
    internal int Pictures;

    [Test]
    public void TheCaretStartsTheNextDrawnLineWithWhiteSpaceFromCodeOrAStyleSheet()
    {
        Check(true);
        Check(false);
    }

    private void Check(bool fromCode)
    {
        const int width = 96, height = 100;
        var doc = new Document(width, height);
        try
        {
            Expect.True(doc.AddStyle(new StyleSheet("field", "TextField { width: 72px; height: 100px; padding: 0 4px; " +
                "border-width: 0; border-radius: 0; margin: 0; font-size: 16px; line-height: 20px; color: #00ff00; background-color: #000000; " +
                (fromCode ? "}" : "white-space: normal; }"))));
            var field = new TextField { Multiline = true };
            if (fromCode) field.Style.WhiteSpace = WhiteSpace.Normal;
            doc.Root.Add(field);
            doc.Update();
            field.Focus();
            const string text = "MMMMMMMMMMMM";
            doc.Type(text);
            doc.Update();
            field.CaretIndex = 0;
            doc.Key(Key.End);
            int split = field.CaretIndex;
            Expect.True(split > 0 && split < text.Length && field.Value == text);
            doc.Key(Key.Right);
            Expect.True(field.CaretIndex == split);
            var pixels = new byte[width * height * 4];
            if (doc.Render(pixels, width, height))
            {
                ++Pictures;
                bool Green(int x, int y) => pixels[(y * width + x) * 4 + 1] > 220;
                for (int y = 20; y < 40; ++y) Expect.True(Green(4, y), "caret at the start of line two");
                Expect.True(!Green(4, 19) && !Green(4, 40) && !Green(3, 20) && !Green(5, 20), "one by twenty pixels");
                Expect.True(field.ScrollOffset.x == 0);
            }
            field.CaretIndex = 0;
            doc.Click(new Vec2(4, 30));
            Expect.True(field.CaretIndex == split);
        }
        finally { doc.Destroy(); }
    }
}
