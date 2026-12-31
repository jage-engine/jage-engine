// source: own, manual 60 "Document and changes"
namespace Jage
{
    /// <summary>Road network services (manual 60).</summary>
    public static class Roads
    {
        /// <summary>Build a street and return feet with chosen answers, per-way contacts, checks, mesh cost and drain positions as JSON.</summary>
        public static string Street(string network, params string[] surveys) =>
            RoadSurvey.Read("street", network, surveys);

        /// <summary>Add a thing or row, change a numbered part or apply another network edit and return the hand file and combined network as JSON (manual 60).</summary>
        public static string Edit(string network, string edit, params string[] surveys) =>
            RoadSurvey.Read("edit", network, surveys, edit);

        internal static string Request(string json) => ModuleServices.Request(null, "roads", json);
    }
}
