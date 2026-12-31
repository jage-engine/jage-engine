// source: own, manual 60 "Survey import and review"
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Text.Json;

namespace Jage
{
    /// <summary>Road surveys in memory. All inputs are JSON except the source texts (manual 60).</summary>
    public static class RoadSurvey
    {
        /// <summary>Fit a new base and report changes. Supply the previous base to reuse its table.</summary>
        public static string Import(IReadOnlyDictionary<string, string> files, string? table = null,
                                    string? world = null, string? network = null, string? previous = null)
        {
            using var buffer = new MemoryStream();
            using (var json = new Utf8JsonWriter(buffer))
            {
                json.WriteStartObject();
                json.WriteString("op", "import");
                if (network != null) json.WriteString("network", network);
                if (previous != null) json.WriteString("previous", previous);
                if (table != null) { json.WritePropertyName("table"); json.WriteRawValue(table); }
                if (world != null) { json.WritePropertyName("world"); json.WriteRawValue(world); }
                json.WriteStartObject("files");
                foreach (var file in files) json.WriteString(file.Key, file.Value);
                json.WriteEndObject();
                json.WriteEndObject();
            }
            return Roads.Request(Encoding.UTF8.GetString(buffer.ToArray()));
        }

        /// <summary>List filled corners, disagreements and checks in the order to review them.</summary>
        public static string Review(string network, params string[] surveys) => Read("review", network, surveys);

        /// <summary>List the sources, licences and credit lines.</summary>
        public static string Credits(string network, params string[] surveys) => Read("credits", network, surveys);

        internal static string Read(string operation, string network, string[] surveys, string? edit = null)
        {
            using var buffer = new MemoryStream();
            using (var json = new Utf8JsonWriter(buffer))
            {
                json.WriteStartObject();
                json.WriteString("op", operation);
                if (edit != null) { json.WritePropertyName("edit"); json.WriteRawValue(edit); }
                if (network != null) json.WriteString("network", network);
                json.WriteStartArray("surveys");
                foreach (var survey in surveys) json.WriteStringValue(survey);
                json.WriteEndArray();
                json.WriteEndObject();
            }
            return Roads.Request(Encoding.UTF8.GetString(buffer.ToArray()));
        }
    }
}
