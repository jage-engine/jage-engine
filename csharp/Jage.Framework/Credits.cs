namespace Jage.Framework;

/// <summary>The credits page: the title and the people of assets/ui/credits.json, and the engine.</summary>
public static class Credits
{
    /// <summary>Opens the page on the menu stack. Back closes it.</summary>
    public static bool Open() => Menus.OpenCredits();
}
