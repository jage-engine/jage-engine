// Telemetry CLI and MCP parity tests: schema validation, consent inspection, delivery queue metadata and safe redaction (manual 51).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/framework/telemetry_inspect.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace fw = jage::framework;
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

struct GameplayOnlyProbeEvent {
    std::int32_t amount = 0;
};
JAGE_EVENT(GameplayOnlyProbeEvent, 1) {
    JAGE_FIELD(amount);
}

namespace {

constexpr const char* kSecretApiKey = "sk-live-SUPERSECRET-KEY-987654";
constexpr const char* kSecretContact = "secret-dpo@private.example";
constexpr const char* kSecretPayload = "PLAYER_SECRET_CHAT_PAYLOAD_XYZ";
constexpr const char* kSecretCrashMsg = "CRASH_SECRET_MESSAGE_ABC";
constexpr const char* kSecretLogLine = "LOG_SECRET_LINE_DEF";
constexpr const char* kSecretStack = "STACK_SECRET_FRAME_GHI";
constexpr const char* kSecretReport = "REPORT_RAW_SECRET_JKL";
constexpr const char* kSecretUrlPass = "hunter2pass";
constexpr const char* kSecretUrlTok = "urltok999";

j::Value parse_json(std::string_view text) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    return v;
}

bool contains(std::string_view hay, std::string_view needle) {
    return hay.find(needle) != std::string_view::npos;
}

void assert_no_secrets(std::string_view output) {
    for (const char* s : {kSecretApiKey, kSecretContact, kSecretPayload, kSecretCrashMsg, kSecretLogLine, kSecretStack, kSecretReport, kSecretUrlPass, kSecretUrlTok})
        JAGE_CHECK(!contains(output, s));
}

struct CliReply {
    int exit_code = -1;
    std::string output;
};

CliReply run_cli(std::vector<std::string> args, int expected_exit = 0) {
    std::vector<std::string_view> argv;
    argv.push_back("telemetry");
    for (const std::string& a : args) argv.push_back(a);
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, argv, res, expected_exit));
    return {res.exit_code, res.stdout_text};
}

CliReply run_mcp(ed::McpServer& server, std::string_view args_line, bool& refused) {
    refused = false;
    const j::Value req(j::Object{
        {"jsonrpc", j::Value("2.0")},
        {"id", j::Value(7)},
        {"method", j::Value("tools/call")},
        {"params", j::Value(j::Object{
            {"name", j::Value("cli.telemetry")},
            {"arguments", j::Value(j::Object{{"args", j::Value(std::string(args_line))}})},
        })},
    });
    const std::string reply_line = server.handle(j::write(req));
    const j::Value reply = parse_json(reply_line);
    const j::Value* result = reply.find("result");
    JAGE_CHECK(result != nullptr);
    if (result == nullptr) { refused = true; return {-1, reply_line}; }
    const j::Value* content = result->find("content");
    JAGE_CHECK(content != nullptr && content->type() == j::Type::Array && !content->as_array().empty());
    const std::string text = content->as_array().front().find("text")->as_string();
    j::Value body;
    j::ParseError perr;
    if (!j::parse(text, body, perr) || body.type() != j::Type::Object || body.find("exit_code") == nullptr) {
        refused = true;
        return {-1, text};
    }
    const int code = static_cast<int>(body.find("exit_code")->as_int());
    const j::Value* out = body.find("output");
    return {code, out != nullptr && out->type() == j::Type::String ? out->as_string() : std::string{}};
}

std::string write_synthetic_project(const std::string& root, j::Object telemetry_cfg, std::string& policy_hex) {
    std::string err;
    JAGE_CHECK(jage::scene::Project::create(root, "TelemetryDemo", err));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text));
    j::Value proj = parse_json(text);
    const j::Value cfg_val(std::move(telemetry_cfg));
    policy_hex = jage::core::sha256(j::write_line(cfg_val)).hex();
    j::Value* settings = proj.find("settings");
    JAGE_CHECK(settings != nullptr && settings->type() == j::Type::Object);
    settings->set("framework", j::Value(true));
    settings->set("telemetry", cfg_val);
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), j::write(proj) + "\n"));
    return root;
}

j::Object valid_telemetry_config() {
    return j::Object{
        {"endpoint", j::Value("https://telemetry.example.eu/v1/batch")},
        {"apiKey", j::Value(kSecretApiKey)},
        {"selfHostedEu", j::Value(true)},
        {"controller", j::Value("SilentFuture GmbH")},
        {"privacyContact", j::Value(kSecretContact)},
        {"privacyVersion", j::Value(2)},
        {"retentionDays", j::Value(30)},
        {"captureErrors", j::Value(true)},
        {"flushIntervalSeconds", j::Value(60)},
    };
}

void write_synthetic_queue(const std::string& data_root, const std::string& policy_hex, bool crashes, bool usage) {
    const std::string pdir = p::join(data_root, "jage-privacy");
    const std::string rdir = p::join(data_root, "jage-reports");
    JAGE_CHECK(p::create_directories(pdir) && p::create_directories(rdir));
    const std::string id1 = "11111111111111111111111111111111";
    const std::string id2 = "22222222222222222222222222222222";
    const std::string id3 = "33333333333333333333333333333333";
    const j::Value state(j::Object{
        {"policy", j::Value(policy_hex)},
        {"date", j::Value("2026-12-20T10:00:00Z")},
        {"crashes", j::Value(crashes)},
        {"usage", j::Value(usage)},
        {"logKey", j::Value("")},
        {"logStart", j::Value(0)},
        {"running", j::Value(true)},
        {"items", j::Value(j::Array{
            j::Value(j::Object{
                {"id", j::Value(id1)},
                {"sessionId", j::Value("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")},
                {"time", j::Value("2026-12-23T12:00:00Z")},
                {"name", j::Value("level_completed")},
                {"properties", j::Value(j::Array{
                    j::Value(j::Object{{"key", j::Value("stage")}, {"value", j::Value(kSecretPayload)}}),
                    j::Value(j::Object{{"key", j::Value("player_token")}, {"value", j::Value(kSecretApiKey)}}),
                })},
            }),
            j::Value(j::Object{
                {"id", j::Value(id2)},
                {"sessionId", j::Value("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")},
                {"time", j::Value("2026-12-23T12:05:00Z")},
                {"kind", j::Value("error")},
                {"type", j::Value("GameplayFault")},
                {"message", j::Value(kSecretCrashMsg)},
                {"fingerprint", j::Value("abcdef0123456789")},
                {"count", j::Value(3)},
                {"log", j::Value(j::Array{j::Value(kSecretLogLine), j::Value("second line")})},
                {"stackTrace", j::Value(kSecretStack)},
            }),
            j::Value(j::Object{
                {"id", j::Value(id3)},
                {"sessionId", j::Value("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")},
                {"time", j::Value("2020-01-01T00:00:00Z")},
                {"name", j::Value("old_event")},
                {"properties", j::Value(j::Array{})},
            }),
            j::Value(j::Object{
                {"id", j::Value(id1)},
                {"sessionId", j::Value("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")},
                {"time", j::Value("2026-12-23T12:10:00Z")},
                {"name", j::Value("level_completed")},
                {"properties", j::Value(j::Array{})},
            }),
        })},
    });
    JAGE_CHECK(p::write_text(p::join(pdir, "consent.json"), j::write_line(state)));
    const std::string report_file = std::string(64, 'a') + ".json";
    JAGE_CHECK(p::write_text(p::join(rdir, report_file), std::string("{\"text\":\"") + kSecretReport + "\"}\n"));
}

}  // namespace

// Schema inspection validates built-in and project schemas and emits diagnostics on malformed or PII-bearing schemas.
JAGE_TEST(telemetry_cli, schema_inspection_and_invalid_schema_diagnostics) {
    const jage::test::TempDir tmp("telemetry-schema");
    const std::string& dir = tmp.path();
    const std::string proj = p::join(dir, "proj");
    std::string policy;
    (void)write_synthetic_project(proj, valid_telemetry_config(), policy);

    const std::string valid_schema = R"({
      "version": 1,
      "events": [
        {
          "name": "level_completed",
          "category": "usage",
          "version": 2,
          "fields": [
            {"name": "stageIndex", "type": "int", "min": 1, "max": 99},
            {"name": "difficulty", "type": "enum", "values": ["normal", "hard"]},
            {"name": "modeTag", "type": "string", "maxLength": 32}
          ]
        }
      ]
    })";
    JAGE_CHECK(p::write_text(p::join(proj, "telemetry.schema.json"), valid_schema));

    fw::TelemetrySchemaReport rep;
    JAGE_CHECK(fw::inspect_telemetry_schema(proj, {}, {}, rep));
    JAGE_CHECK(rep.ok && rep.schema_source == "project" && rep.issues.empty());
    JAGE_CHECK(std::any_of(rep.events.begin(), rep.events.end(), [](const fw::TelemetryEventSpec& e) { return e.name == "session_start" && e.built_in; }));
    JAGE_CHECK(std::any_of(rep.events.begin(), rep.events.end(), [](const fw::TelemetryEventSpec& e) { return e.name == "level_completed" && !e.built_in && e.version == 2 && e.fields.size() == 3; }));
    // Non-telemetry gameplay events stay out of telemetry schema; declared telemetry events (SessionTelemetry) are included.
    JAGE_CHECK(std::none_of(rep.events.begin(), rep.events.end(), [](const fw::TelemetryEventSpec& e) { return e.name == "GameplayOnlyProbeEvent"; }));
    JAGE_CHECK(std::any_of(rep.events.begin(), rep.events.end(), [](const fw::TelemetryEventSpec& e) { return e.name == "SessionTelemetry" && e.built_in && e.category == "usage"; }));

    fw::TelemetrySchemaReport filtered;
    JAGE_CHECK(fw::inspect_telemetry_schema(proj, {}, "level_completed", filtered));
    JAGE_CHECK(filtered.ok && filtered.events.size() == 1 && filtered.events[0].name == "level_completed");

    fw::TelemetrySchemaReport missing_ev;
    JAGE_CHECK(!fw::inspect_telemetry_schema(proj, {}, "does_not_exist", missing_ev));
    JAGE_CHECK(!missing_ev.ok && !missing_ev.issues.empty() && contains(missing_ev.issues[0].message, "unknown telemetry event"));

    // Invalid schema cases: malformed JSON, bad version, duplicate event, bad category, bad type, bad enum, inverted bounds, disallowed PII/credential field.
    const std::string bad_json = p::join(dir, "bad.json");
    JAGE_CHECK(p::write_text(bad_json, "{not json"));
    JAGE_CHECK(!fw::inspect_telemetry_schema({}, bad_json, {}, rep) && !rep.ok && contains(rep.issues[0].message, "invalid schema JSON"));

    const std::string bad_ver = p::join(dir, "bad-ver.json");
    JAGE_CHECK(p::write_text(bad_ver, R"({"version": 9, "events": []})"));
    JAGE_CHECK(!fw::inspect_telemetry_schema({}, bad_ver, {}, rep) && !rep.ok && contains(rep.issues[0].message, "unsupported schema version"));

    const std::string bad_rules = p::join(dir, "bad-rules.json");
    JAGE_CHECK(p::write_text(bad_rules, R"({
      "version": 1,
      "events": [
        {"name": "session_start", "category": "usage", "fields": []},
        {
          "name": "bad_event",
          "category": "marketing",
          "fields": [
            {"name": "email", "type": "string"},
            {"name": "apiKey", "type": "string"},
            {"name": "player_token", "type": "string"},
            {"name": "score", "type": "int", "min": 10, "max": 2},
            {"name": "mode", "type": "enum", "values": []},
            {"name": "label", "type": "string", "maxLength": 1000},
            {"name": "mystery", "type": "blob"}
          ]
        }
      ]
    })"));
    JAGE_CHECK(!fw::inspect_telemetry_schema({}, bad_rules, {}, rep) && !rep.ok);
    const std::string err_text = rep.text();
    JAGE_CHECK(contains(err_text, "duplicate event name"));
    JAGE_CHECK(contains(err_text, "invalid category"));
    JAGE_CHECK(contains(err_text, "disallowed for telemetry"));
    JAGE_CHECK(contains(err_text, "min must not exceed max"));
    JAGE_CHECK(contains(err_text, "non-empty 'values' array"));
    JAGE_CHECK(contains(err_text, "maxLength must be an integer between 1 and 512"));
    JAGE_CHECK(contains(err_text, "invalid field type"));
}

// Consent and queue inspection report exact status without leaking apiKey, contacts, credentials or raw player payloads.
JAGE_TEST(telemetry_cli, consent_and_queue_inspection_are_safe_without_payloads_or_credentials) {
    const jage::test::TempDir tmp("telemetry-safe");
    const std::string& dir = tmp.path();
    const std::string proj = p::join(dir, "proj");
    const std::string data = p::join(proj, "data");
    std::string policy;
    (void)write_synthetic_project(proj, valid_telemetry_config(), policy);
    write_synthetic_queue(data, policy, true, false);

    fw::TelemetryConsentReport crep;
    JAGE_CHECK(fw::inspect_telemetry_consent(proj, data, crep));
    JAGE_CHECK(crep.ok && crep.framework_enabled && crep.self_hosted_eu && crep.configured);
    JAGE_CHECK(crep.endpoint_valid && crep.safe_endpoint == "https://telemetry.example.eu/v1/batch");
    JAGE_CHECK(crep.api_key_configured && crep.api_key_valid && crep.controller_present && crep.privacy_contact_present);
    JAGE_CHECK(crep.consent_file_present && crep.consent_valid && crep.policy_matches && crep.answered);
    JAGE_CHECK(crep.crashes && !crep.usage && crep.unclean_exit_pending && crep.queued_items == 4u);
    assert_no_secrets(j::write(crep.json()));
    assert_no_secrets(crep.text());

    // Policy mismatch invalidates stored consent flags.
    auto bumped = valid_telemetry_config();
    j::Value bumped_v(std::move(bumped));
    bumped_v.set("privacyVersion", j::Value(3));
    std::string new_policy;
    const std::string proj_v3 = p::join(dir, "proj-v3");
    (void)write_synthetic_project(proj_v3, bumped_v.as_object(), new_policy);
    fw::TelemetryConsentReport mismatch;
    JAGE_CHECK(fw::inspect_telemetry_consent(proj_v3, data, mismatch));
    JAGE_CHECK(mismatch.ok && mismatch.consent_valid && !mismatch.policy_matches && !mismatch.answered && !mismatch.crashes && !mismatch.usage);

    // Credentialed or non-HTTPS endpoint is rejected and never echoed.
    auto bad_cfg = valid_telemetry_config();
    j::Value bad_v(std::move(bad_cfg));
    bad_v.set("endpoint", j::Value(std::string("https://admin:") + kSecretUrlPass + "@telemetry.example.eu/batch?token=" + kSecretUrlTok));
    const std::string proj_bad_url = p::join(dir, "proj-bad-url");
    std::string ignored_policy;
    (void)write_synthetic_project(proj_bad_url, bad_v.as_object(), ignored_policy);
    fw::TelemetryConsentReport bad_url_rep;
    JAGE_CHECK(fw::inspect_telemetry_consent(proj_bad_url, data, bad_url_rep));
    JAGE_CHECK(!bad_url_rep.endpoint_valid && !bad_url_rep.configured && bad_url_rep.safe_endpoint == "[redacted]");
    assert_no_secrets(j::write(bad_url_rep.json()));
    assert_no_secrets(bad_url_rep.text());

    // Queue inspection at fixed reference epoch (2026-12-24T00:00:00Z = 1798070400).
    fw::TelemetryQueueReport qrep;
    JAGE_CHECK(fw::inspect_telemetry_queue(proj, data, qrep, 1798070400));
    JAGE_CHECK(qrep.ok && qrep.exists && qrep.valid && qrep.policy_matches && qrep.within_limits);
    JAGE_CHECK(qrep.item_count == 4u && qrep.event_count == 3u && qrep.crash_count == 1u);
    JAGE_CHECK(qrep.expired_count == 1u && qrep.unconsented_count == 3u && qrep.duplicate_id_count == 1u && qrep.malformed_count == 0u);
    JAGE_CHECK(qrep.report_queue_count == 1u && qrep.report_queue_bytes > 0u);
    JAGE_CHECK(qrep.entries.size() == 4u);
    JAGE_CHECK(qrep.entries[0].id_prefix == "11111111" && qrep.entries[0].name == "level_completed" && qrep.entries[0].property_count == 2u);
    JAGE_CHECK((qrep.entries[0].property_keys == std::vector<std::string>{"stage", "[redacted]"}));
    JAGE_CHECK(qrep.entries[1].category == "crash" && qrep.entries[1].name == "error" && qrep.entries[1].fingerprint == "abcdef0123456789" &&
               qrep.entries[1].repeat_count == 3u && qrep.entries[1].log_line_count == 2u && qrep.entries[1].has_stack_trace);
    JAGE_CHECK(qrep.entries[2].expired);
    // Seven and a half days on, the queue drops every item although retentionDays is 30, and the report says the same.
    fw::TelemetryQueueReport aged;
    JAGE_CHECK(fw::inspect_telemetry_queue(proj, data, aged, 1798070400 + 7 * 86400) && aged.expired_count == 4u);
    const std::string qjson = j::write(qrep.json());
    const std::string qtxt = qrep.text();
    assert_no_secrets(qjson);
    assert_no_secrets(qtxt);

    // Corrupt consent.json fails cleanly.
    const std::string corrupt_data = p::join(dir, "corrupt");
    JAGE_CHECK(p::create_directories(p::join(corrupt_data, "jage-privacy")));
    JAGE_CHECK(p::write_text(p::join(corrupt_data, "jage-privacy/consent.json"), "{broken"));
    JAGE_CHECK(!fw::inspect_telemetry_consent(proj, corrupt_data, crep) && !crep.ok);
    JAGE_CHECK(!fw::inspect_telemetry_queue(proj, corrupt_data, qrep) && !qrep.ok);
}

// Registered jage telemetry CLI and MCP cli.telemetry produce byte-identical outputs and enforce MCP path confinement.
JAGE_TEST(telemetry_cli, cli_and_mcp_parity_on_synthetic_data_and_confinement) {
    const jage::test::TempDir tmp("telemetry-parity", false);
    const jage::test::TempDir outside("telemetry-outside");
    const std::string& proj = tmp.path();
    const std::string data = p::join(proj, "data");
    std::string policy;
    (void)write_synthetic_project(proj, valid_telemetry_config(), policy);
    write_synthetic_queue(data, policy, true, true);
    JAGE_CHECK(p::write_text(p::join(proj, "telemetry.schema.json"),
                             R"({"version":1,"events":[{"name":"match_end","category":"usage","fields":[{"name":"durationSec","type":"int","min":0}]}]})"));
    JAGE_CHECK(p::write_text(p::join(proj, "bad.schema.json"),
                             R"({"version":1,"events":[{"name":"bad_ev","fields":[{"name":"email","type":"string"}]}]})"));
    JAGE_CHECK(p::write_text(p::join(outside.path(), "outside.schema.json"),
                             R"({"version":1,"events":[]})"));

    struct ScopedCwd {
        std::string saved;
        explicit ScopedCwd(const std::string& next) : saved(p::current_directory()) { (void)p::set_current_directory(next); }
        ~ScopedCwd() { if (!saved.empty()) (void)p::set_current_directory(saved); }
    } const cwd_guard(proj);

    ed::Session session;
    session.autosave_enabled = false;
    session.jage_program = JAGE_CLI_BINARY;  // cli.telemetry runs jage as a child
    std::string open_err;
    JAGE_CHECK(session.open_project(proj, open_err));
    ed::McpServer full_srv(session, ed::ToolSurface::Full);
    ed::McpServer chan_srv(session, ed::ToolSurface::Channel);

    // Verify cli.telemetry is advertised on tools/list.
    const std::string list_reply = full_srv.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
    JAGE_CHECK(contains(list_reply, "\"cli.telemetry\""));

    auto check_parity = [&](std::vector<std::string> cli_args, int expected_code) {
        std::string mcp_args;
        for (std::size_t i = 0; i < cli_args.size(); ++i) {
            if (i > 0) mcp_args += ' ';
            const bool quote = cli_args[i].find(' ') != std::string::npos;
            if (quote) mcp_args += '"';
            mcp_args += cli_args[i];
            if (quote) mcp_args += '"';
        }
        const CliReply c = run_cli(cli_args, expected_code);
        bool refused = false;
        const CliReply m = run_mcp(full_srv, mcp_args, refused);
        JAGE_CHECK(!refused);
        JAGE_CHECK(c.exit_code == expected_code && m.exit_code == expected_code);
        JAGE_CHECK(c.output == m.output);
        if (c.output != m.output)
            std::printf("    parity mismatch for [%s]:\n      cli: %s\n      mcp: %s\n", mcp_args.c_str(), c.output.c_str(), m.output.c_str());
        assert_no_secrets(c.output);
        assert_no_secrets(m.output);
        return c.output;
    };

    const std::string schema_json = check_parity({"schema", "--project", proj, "--json"}, 0);
    JAGE_CHECK(contains(schema_json, "\"match_end\"") && contains(schema_json, "\"session_start\""));
    (void)check_parity({"schema", "--project", proj, "--event", "match_end"}, 0);
    const std::string bad_schema = check_parity({"schema", "--schema", p::join(proj, "bad.schema.json"), "--json"}, 1);
    JAGE_CHECK(contains(bad_schema, "disallowed for telemetry"));
    const std::string consent_json = check_parity({"consent", "--project", proj, "--data", data, "--json"}, 0);
    JAGE_CHECK(contains(consent_json, "\"apiKeyConfigured\": true") && contains(consent_json, "\"answered\": true"));
    const std::string queue_json = check_parity({"queue", "--project", proj, "--data", data, "--json"}, 0);
    JAGE_CHECK(contains(queue_json, "\"itemCount\": 4") && contains(queue_json, "\"reportQueueCount\": 1"));
    const std::string scrubbed = check_parity({"scrub", "--text", "user=Alice token=secret99", "--json"}, 0);
    JAGE_CHECK(contains(scrubbed, "[redacted]") && !contains(scrubbed, "Alice") && !contains(scrubbed, "secret99"));
    const std::string scrub_input_file = p::join(proj, "scrub-sample.txt");
    JAGE_CHECK(p::write_text(scrub_input_file, "contact alice@example.com token=secret99"));
    const std::string scrubbed_file = check_parity({"scrub", "--file", scrub_input_file, "--json"}, 0);
    JAGE_CHECK(contains(scrubbed_file, "[redacted]") && !contains(scrubbed_file, "alice@example.com") && !contains(scrubbed_file, "secret99"));
    // Unified telemetry subcommands all resolve through the single jage telemetry / cli.telemetry command.
    const std::string listed = check_parity({"list", "--json"}, 0);
    JAGE_CHECK(contains(listed, "\"SessionTelemetry\""));
    const std::string insp = check_parity({"inspector", "SessionTelemetry"}, 0);
    JAGE_CHECK(contains(insp, "\"duration_seconds\""));
    const std::string docs_md = check_parity({"docs"}, 0);
    JAGE_CHECK(contains(docs_md, "## SessionTelemetry"));
    const std::string gen_cpp = check_parity({"generate", "--cpp"}, 0);
    JAGE_CHECK(contains(gen_cpp, "SessionTelemetrySpec"));
    const std::string payload_ok_file = p::join(proj, "payload-ok.json");
    const std::string payload_bad_file = p::join(proj, "payload-bad.json");
    JAGE_CHECK(p::write_text(payload_ok_file, R"({"$v":1,"duration_seconds":10,"clean_exit":true,"crash_count":0})"));
    JAGE_CHECK(p::write_text(payload_bad_file, R"({"$v":1,"duration_seconds":10,"extra":1})"));
    const std::string val_ok = check_parity({"validate", "SessionTelemetry", "--payload-file", payload_ok_file, "--json"}, 0);
    JAGE_CHECK(contains(val_ok, "\"ok\": true"));
    const std::string val_bad = check_parity({"validate", "SessionTelemetry", "--payload-file", payload_bad_file, "--json"}, 1);
    JAGE_CHECK(contains(val_bad, "\"ok\": false") && contains(val_bad, "undeclared"));
    const CliReply cli_inline = run_cli({"validate", "SessionTelemetry", "--payload", R"({"$v":1,"duration_seconds":10,"clean_exit":true,"crash_count":0})", "--json"});
    JAGE_CHECK(cli_inline.exit_code == 0 && contains(cli_inline.output, "\"ok\": true"));

    // Large (> 8 KiB) multi-line scrub --file keeps clean lines intact while scrubbing private tokens.
    std::string big_text;
    for (int i = 0; i < 200; ++i) big_text += "frame tick steady line " + std::to_string(i) + " with alice@example.com\n";
    JAGE_CHECK(big_text.size() > 8192u);
    const std::string big_file = p::join(proj, "big-scrub.txt");
    JAGE_CHECK(p::write_text(big_file, big_text));
    const std::string big_out = check_parity({"scrub", "--file", big_file, "--json"}, 0);
    JAGE_CHECK(contains(big_out, "frame tick steady line 159") && contains(big_out, "[redacted]") && !contains(big_out, "alice@example.com"));

    // consent and queue require --project or --data instead of reading the CLI's own data folder.
    const CliReply no_src_consent = run_cli({"consent", "--json"}, 1);
    const CliReply no_src_queue = run_cli({"queue", "--json"}, 1);
    JAGE_CHECK(no_src_consent.exit_code == 1 && no_src_queue.exit_code == 1);
    const std::string chk_ok = check_parity({"check", "--endpoint", "https://telemetry.example.eu/v1/batch", "--json"}, 0);
    JAGE_CHECK(contains(chk_ok, "\"valid\": true"));
    const std::string chk_bad = check_parity({"check", "--endpoint", "http://telemetry.example.eu/v1/batch?api_key=secret99", "--json"}, 1);
    JAGE_CHECK(contains(chk_bad, "\"valid\": false") && !contains(chk_bad, "secret99"));

    // MCP channel refuses cli.telemetry and Full MCP refuses paths outside the open project.
    bool chan_refused = false;
    const CliReply ch = run_mcp(chan_srv, "schema --json", chan_refused);
    JAGE_CHECK(chan_refused && contains(ch.output, "refused on this channel"));

    bool out_refused = false;
    const CliReply out_rep = run_mcp(full_srv, "schema --schema " + p::join(outside.path(), "outside.schema.json") + " --json", out_refused);
    JAGE_CHECK(out_refused && contains(out_rep.output, "refused"));

    // MCP refuses validate --payload-file outside the open project and refuses scrub --stdin without blocking.
    const std::string outside_payload = p::join(outside.path(), "outside-payload.json");
    JAGE_CHECK(p::write_text(outside_payload, R"({"$v":1,"duration_seconds":1,"clean_exit":true,"crash_count":0})"));
    bool pf_refused = false;
    const CliReply pf_rep = run_mcp(full_srv, "validate SessionTelemetry --payload-file " + outside_payload + " --json", pf_refused);
    JAGE_CHECK(pf_refused && contains(pf_rep.output, "refused"));

    bool stdin_refused = false;
    const CliReply stdin_rep = run_mcp(full_srv, "scrub --stdin --json", stdin_refused);
    JAGE_CHECK(!stdin_refused && stdin_rep.exit_code == 2 && contains(stdin_rep.output, "--stdin"));
}

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
