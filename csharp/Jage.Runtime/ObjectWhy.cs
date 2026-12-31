// source: own, manual 22 "Asking about an object"
#if JAGE_ENGINE_SERVICES
using System;
using System.IO;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;

namespace Jage
{
    /// <summary>Ask the editor about one object through its open MCP connection (manual 14, "Why?").</summary>
    public static class ObjectWhy
    {
        /// <summary>Write a tools/call request for object.why. The object and optional collision partner use scene local IDs.</summary>
        public static string Request(long requestId, string id, string question, string? element = null, string? other = null, string? view = null)
        {
            using var stream = new MemoryStream();
            using (var json = new Utf8JsonWriter(stream))
            {
                json.WriteStartObject();
                json.WriteString("jsonrpc", "2.0");
                json.WriteNumber("id", requestId);
                json.WriteString("method", "tools/call");
                json.WriteStartObject("params");
                json.WriteString("name", "object.why");
                json.WriteStartObject("arguments");
                json.WriteString("id", id);
                json.WriteString("question", question);
                if (element != null) json.WriteString("element", element);
                if (other != null) json.WriteString("other", other);
                if (view != null) json.WriteString("view", view);
                json.WriteEndObject();
                json.WriteEndObject();
                json.WriteEndObject();
            }
            return Encoding.UTF8.GetString(stream.GetBuffer(), 0, (int)stream.Length);
        }

        private static JsonElement Error(string message)
        {
            using var stream = new MemoryStream();
            using (var json = new Utf8JsonWriter(stream))
            {
                json.WriteStartObject();
                json.WriteString("state", "error");
                json.WriteString("summary", message);
                json.WriteEndObject();
            }
            using var error = JsonDocument.Parse(stream.ToArray());
            return error.RootElement.Clone();
        }

        /// <summary>Use a dedicated initialized editor channel. Check state for error or pending before reading findings and proof.</summary>
        public static async Task<JsonElement> AskAsync(TextWriter input, TextReader output, long requestId, string id, string question,
            string? element = null, string? other = null, string? view = null, CancellationToken cancellation = default)
        {
            string request = Request(requestId, id, question, element, other, view);
            await input.WriteLineAsync(request.AsMemory(), cancellation).ConfigureAwait(false);
            await input.FlushAsync(cancellation).ConfigureAwait(false);
            while (await output.ReadLineAsync(cancellation).ConfigureAwait(false) is string line)
            {
                using var response = JsonDocument.Parse(line);
                var root = response.RootElement;
                if (!root.TryGetProperty("id", out var number) || number.ValueKind != JsonValueKind.Number || number.GetInt64() != requestId) continue;
                if (root.TryGetProperty("error", out var error)) return Error(error.ToString());
                var result = root.GetProperty("result");
                string text = result.GetProperty("content")[0].GetProperty("text").GetString() ?? "";
                if (result.TryGetProperty("isError", out var failed) && failed.GetBoolean()) return Error(text);
                using var answer = JsonDocument.Parse(text);
                return answer.RootElement.Clone();
            }
            return Error("The editor closed before it answered object.why.");
        }
    }
}
#endif
