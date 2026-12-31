// Versioned telemetry event declarations, strict validation, round trip, and deterministic generated surfaces (manual 03, 51).
#include <cmath>
#include <cstdint>
#include <limits>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace s = jage::schema;
namespace j = jage::core::json;


enum class TelemetryMode : std::uint8_t { Story = 0, Arcade = 1, Coop = 2 };
JAGE_ENUM(TelemetryMode, {"Story", 0}, {"Arcade", 1}, {"Coop", 2});

struct TelemetryDetail {
    std::int32_t chapter = 1;
    bool assisted = false;
};
JAGE_STRUCT(TelemetryDetail, 1) {
    b.internal();
    JAGE_FIELD(chapter).range(1, 20).doc("chapter index");
    JAGE_FIELD(assisted).doc("assist mode active");
}

struct AlphaTelemetryEvent {
    std::int32_t level = 1;
    float duration = 0.0f;
    TelemetryMode mode = TelemetryMode::Story;
    s::StringId zone;
    TelemetryDetail detail;
};
JAGE_TELEMETRY_EVENT(AlphaTelemetryEvent, 2) {
    b.internal();
    b.category(s::TelemetryCategory::Usage);
    b.doc("Player entered a game level");
    b.inspector("window=Alpha Telemetry");
    JAGE_FIELD(level).range(1, 100).inspector("group=Level").doc("1-based level number");
    JAGE_FIELD(duration).min(0.0).doc("load time in seconds");
    JAGE_FIELD(mode).doc("active play mode");
    JAGE_FIELD(zone).doc("developer-defined zone key");
    JAGE_FIELD(detail).doc("nested detail record");
}
JAGE_MIGRATION(AlphaTelemetryEvent, 1)(j::Value& v) {
    if (const j::Value* old = v.find("stage"); old != nullptr && v.find("level") == nullptr) {
        v.set("level", *old);
        v.erase("stage");
    }
}

struct ZetaCrashTelemetryEvent {
    std::uint32_t code = 0;
    bool recoverable = false;
};
JAGE_TELEMETRY_EVENT(ZetaCrashTelemetryEvent, 1) {
    b.internal();
    b.category(s::TelemetryCategory::Crash);
    b.doc("Structured crash checkpoint");
    JAGE_FIELD(code).range(0, 9999).doc("engine checkpoint code");
    JAGE_FIELD(recoverable).doc("whether execution could continue");
}

struct NonTelemetryComponent {
    std::int32_t value = 0;
};
JAGE_COMPONENT(NonTelemetryComponent, 1) {
    b.internal();
    JAGE_FIELD(value);
}


enum class TelemetryAliasEnum : std::uint8_t { Primary = 0, Alias = 0, Alternate = 1 };
JAGE_ENUM(TelemetryAliasEnum, {"Primary", 0}, {"Alias", 0}, {"Alternate", 1});

struct FixedStringTest64 {
    std::uint16_t length = 0;
    std::uint8_t bytes[62]{};
};
JAGE_STRUCT(FixedStringTest64, 1) {
    b.internal();
    JAGE_FIELD(length);
    JAGE_FIELD(bytes);
}

struct VersionedNestedMeta {
    std::int32_t rank = 1;
};
JAGE_STRUCT(VersionedNestedMeta, 2) {
    b.internal();
    JAGE_FIELD(rank).range(0, 100);
}
static int g_nested_meta_migrations = 0;
JAGE_MIGRATION(VersionedNestedMeta, 1)(j::Value& object) {
    ++g_nested_meta_migrations;
    if (const auto* old = object.find("old_rank"); old != nullptr) {
        object.set("rank", *old);
        object.erase("old_rank");
    }
}

struct RichSchemaTelemetryEvent {
    FixedStringTest64 contact{};
    VersionedNestedMeta meta{};
    TelemetryAliasEnum alias = TelemetryAliasEnum::Primary;
    s::Buffer<std::int32_t, 4> samples{};
};
JAGE_TELEMETRY_EVENT(RichSchemaTelemetryEvent, 1) {
    b.internal();
    b.category(s::TelemetryCategory::Usage);
    JAGE_FIELD(contact);
    JAGE_FIELD(meta);
    JAGE_FIELD(alias);
    JAGE_FIELD(samples);
}

namespace {

j::Value parse_obj(std::string_view text) {
    j::Value v;
    j::ParseError err;
    JAGE_CHECK(j::parse(text, v, err));
    return v;
}

}  // namespace

JAGE_TEST(telemetry, typed_event_round_trip_and_version_migration) {
    const s::Type* t = s::find_type("AlphaTelemetryEvent");
    JAGE_CHECK(t != nullptr && t->is_telemetry && !t->is_component && !t->is_event);
    JAGE_CHECK(t->version == 2 && t->telemetry_category == s::TelemetryCategory::Usage);
    const s::Type* crash_t = s::find_type("ZetaCrashTelemetryEvent");
    JAGE_CHECK(crash_t != nullptr && crash_t->is_telemetry && crash_t->telemetry_category == s::TelemetryCategory::Crash);

    AlphaTelemetryEvent in;
    in.level = 12;
    in.duration = 2.5f;
    in.mode = TelemetryMode::Coop;
    in.zone = s::intern("citadel_gate");
    in.detail.chapter = 4;
    in.detail.assisted = true;

    j::Value encoded;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::telemetry_to_json(in, encoded, issues) && issues.empty());
    JAGE_CHECK(encoded.find("$v") != nullptr && encoded.find("$v")->as_int() == 2);
    JAGE_CHECK(encoded.find("mode") != nullptr && encoded.find("mode")->as_string() == "Coop");
    JAGE_CHECK(encoded.find("zone") != nullptr && encoded.find("zone")->as_string() == "citadel_gate");

    AlphaTelemetryEvent out;
    JAGE_CHECK(s::telemetry_from_json(encoded, out, issues) && issues.empty());
    JAGE_CHECK(out.level == in.level && out.duration == in.duration && out.mode == in.mode &&
               out.zone.hash == in.zone.hash && out.detail.chapter == in.detail.chapter && out.detail.assisted == in.detail.assisted);

    // Version 1 payload migrates cleanly to version 2 ("stage" -> "level").
    const j::Value v1 = parse_obj(R"({"$v":1,"stage":7,"duration":1.25,"mode":"Arcade","zone":"harbor","detail":{"chapter":2,"assisted":false}})");
    AlphaTelemetryEvent migrated;
    JAGE_CHECK(s::telemetry_from_json(v1, migrated, issues) && issues.empty());
    JAGE_CHECK(migrated.level == 7 && migrated.mode == TelemetryMode::Arcade && migrated.detail.chapter == 2);
}

JAGE_TEST(telemetry, rejects_invalid_and_undeclared_fields) {
    // 1) Undeclared field at root is rejected with an error issue.
    {
        const j::Value extra = parse_obj(R"({"$v":2,"level":3,"duration":1.0,"mode":"Story","extra_pii":"Alice"})");
        AlphaTelemetryEvent out;
        std::vector<s::Issue> issues;
        JAGE_CHECK(!s::telemetry_from_json(extra, out, issues));
        JAGE_CHECK(!issues.empty() && issues[0].error && issues[0].field == "extra_pii");
    }
    // 2) Undeclared field inside nested struct is rejected.
    {
        const j::Value nested_extra = parse_obj(R"({"$v":2,"level":3,"detail":{"chapter":2,"secret":99}})");
        AlphaTelemetryEvent out;
        std::vector<s::Issue> issues;
        JAGE_CHECK(!s::telemetry_from_json(nested_extra, out, issues));
        JAGE_CHECK(!issues.empty() && issues[0].error && issues[0].field == "detail.secret");
    }
    // 3) Out-of-range value rejected in both from_json and to_json.
    {
        const j::Value oob = parse_obj(R"({"$v":2,"level":250,"duration":1.0})");
        AlphaTelemetryEvent out;
        std::vector<s::Issue> issues;
        JAGE_CHECK(!s::telemetry_from_json(oob, out, issues) && !issues.empty());
        AlphaTelemetryEvent bad;
        bad.level = 0;
        j::Value encoded;
        issues.clear();
        JAGE_CHECK(!s::telemetry_to_json(bad, encoded, issues) && !issues.empty());
    }
    // 4) Non-finite float rejected in to_json.
    {
        AlphaTelemetryEvent nan_ev;
        nan_ev.duration = std::numeric_limits<float>::quiet_NaN();
        j::Value encoded;
        std::vector<s::Issue> issues;
        JAGE_CHECK(!s::telemetry_to_json(nan_ev, encoded, issues) && !issues.empty());
    }
    // 5) Invalid enum name and undeclared enum integer rejected.
    {
        const j::Value bad_enum_str = parse_obj(R"({"$v":2,"level":2,"mode":"UnknownMode"})");
        AlphaTelemetryEvent out;
        std::vector<s::Issue> issues;
        JAGE_CHECK(!s::telemetry_from_json(bad_enum_str, out, issues) && !issues.empty());
        const j::Value bad_enum_int = parse_obj(R"({"$v":2,"level":2,"mode":77})");
        issues.clear();
        JAGE_CHECK(!s::telemetry_from_json(bad_enum_int, out, issues) && !issues.empty());
        AlphaTelemetryEvent bad_ev;
        bad_ev.mode = static_cast<TelemetryMode>(77);
        j::Value encoded;
        issues.clear();
        JAGE_CHECK(!s::telemetry_to_json(bad_ev, encoded, issues) && !issues.empty());
    }
    // 6) Unsupported schema version and non-telemetry component type rejected.
    {
        const j::Value future_v = parse_obj(R"({"$v":9,"level":2})");
        AlphaTelemetryEvent out;
        std::vector<s::Issue> issues;
        JAGE_CHECK(!s::telemetry_from_json(future_v, out, issues) && !issues.empty() && issues[0].field == "$v");
        NonTelemetryComponent comp{5};
        j::Value encoded;
        issues.clear();
        JAGE_CHECK(!s::telemetry_to_json(comp, encoded, issues) && !issues.empty());
    }
}

JAGE_TEST(telemetry, generated_cpp_csharp_reference_and_inspector_are_stable) {
    std::string ref1, ref2, cpp1, cpp2, cs1, cs2, insp1, insp2;
    s::docs_telemetry_reference(ref1, true);
    s::docs_telemetry_reference(ref2, true);
    s::docs_telemetry_cpp(cpp1, true);
    s::docs_telemetry_cpp(cpp2, true);
    s::docs_telemetry_csharp(cs1, true);
    s::docs_telemetry_csharp(cs2, true);
    s::docs_telemetry_inspector(insp1, true);
    s::docs_telemetry_inspector(insp2, true);

    JAGE_CHECK(ref1 == ref2 && cpp1 == cpp2 && cs1 == cs2 && insp1 == insp2);

    // Stable alphabetical ordering: AlphaTelemetryEvent precedes ZetaCrashTelemetryEvent across every surface.
    const std::size_t ref_a = ref1.find("## AlphaTelemetryEvent");
    const std::size_t ref_z = ref1.find("## ZetaCrashTelemetryEvent");
    JAGE_CHECK(ref_a != std::string::npos && ref_z != std::string::npos && ref_a < ref_z);
    JAGE_CHECK(ref1.find("Version 2, category usage") != std::string::npos);
    JAGE_CHECK(ref1.find("Version 1, category crash") != std::string::npos);

    const std::size_t cpp_a = cpp1.find("struct AlphaTelemetryEventSpec");
    const std::size_t cpp_z = cpp1.find("struct ZetaCrashTelemetryEventSpec");
    JAGE_CHECK(cpp_a != std::string::npos && cpp_z != std::string::npos && cpp_a < cpp_z);
    JAGE_CHECK(cpp1.find("::jage::framework::record_telemetry(*type, &event, issues)") != std::string::npos);
    JAGE_CHECK(cpp1.find("TelemetryCategory::Crash") != std::string::npos);

    const std::size_t cs_a = cs1.find("public partial struct AlphaTelemetryEvent : Jage.ITelemetryEvent");
    const std::size_t cs_z = cs1.find("public partial struct ZetaCrashTelemetryEvent : Jage.ITelemetryEvent");
    JAGE_CHECK(cs_a != std::string::npos && cs_z != std::string::npos && cs_a < cs_z);
    JAGE_CHECK(cs1.find("Telemetry = true, Category = Jage.TelemetryCategory.Usage") != std::string::npos);
    JAGE_CHECK(cs1.find("Telemetry = true, Category = Jage.TelemetryCategory.Crash") != std::string::npos);
    JAGE_CHECK(cs1.find("public static bool Record(in AlphaTelemetryEvent value)") != std::string::npos);
    JAGE_CHECK(cs1.find("w.WriteNumber(\"$v\", 2u);") != std::string::npos);

    const j::Value insp = parse_obj(insp1);
    JAGE_CHECK(insp.find("format") != nullptr && insp.find("format")->as_string() == "jage-telemetry-inspector");
    const j::Value* events = insp.find("events");
    JAGE_CHECK(events != nullptr && events->type() == j::Type::Array && events->as_array().size() >= 2);
    const j::Value* alpha = nullptr;
    const j::Value* zeta = nullptr;
    for (const j::Value& e : events->as_array()) {
        if (e.find("name")->as_string() == "AlphaTelemetryEvent") alpha = &e;
        if (e.find("name")->as_string() == "ZetaCrashTelemetryEvent") zeta = &e;
    }
    JAGE_CHECK(alpha != nullptr && zeta != nullptr);
    JAGE_CHECK(alpha->find("version")->as_int() == 2 && alpha->find("category")->as_string() == "usage");
    JAGE_CHECK(zeta->find("version")->as_int() == 1 && zeta->find("category")->as_string() == "crash");
    JAGE_CHECK(alpha->find("inspector") != nullptr && !alpha->find("inspector")->as_array().empty());
    JAGE_CHECK(alpha->find("fields") != nullptr && alpha->find("fields")->as_array().size() == 5);
}


JAGE_TEST(telemetry, fixed_string_nested_version_enum_aliases_and_buffer_codegen) {
    RichSchemaTelemetryEvent ev;
    const std::string_view msg = "contact alice@example.com";
    ev.contact.length = static_cast<std::uint16_t>(msg.size());
    std::memcpy(ev.contact.bytes, msg.data(), msg.size());
    ev.meta.rank = 9;
    ev.alias = TelemetryAliasEnum::Alias;
    ev.samples.push_back(3);
    ev.samples.push_back(8);

    j::Value encoded;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::telemetry_to_json(ev, encoded, issues) && issues.empty());

    // FixedString is serialized as a UTF-8 JSON string (not a byte array object).
    const j::Value* cval = encoded.find("contact");
    JAGE_CHECK(cval != nullptr && cval->type() == j::Type::String && cval->as_string() == msg);

    // Nested versioned struct carries $v = 2 so round-trip does not re-run v1->v2 migration.
    const j::Value* mval = encoded.find("meta");
    JAGE_CHECK(mval != nullptr && mval->type() == j::Type::Object);
    JAGE_CHECK(mval->find("$v") != nullptr && mval->find("$v")->as_int() == 2);
    JAGE_CHECK(mval->find("rank") != nullptr && mval->find("rank")->as_int() == 9);

    g_nested_meta_migrations = 0;
    RichSchemaTelemetryEvent decoded;
    JAGE_CHECK(s::telemetry_from_json(encoded, decoded, issues) && issues.empty());
    JAGE_CHECK(g_nested_meta_migrations == 0);
    JAGE_CHECK(decoded.contact.length == msg.size());
    JAGE_CHECK(std::string_view(reinterpret_cast<const char*>(decoded.contact.bytes), decoded.contact.length) == msg);
    JAGE_CHECK(decoded.meta.rank == 9 && decoded.samples.size() == 2 && decoded.samples[0] == 3 && decoded.samples[1] == 8);

    // Invalid UTF-8 and out-of-range FixedString length are rejected before serialization.
    RichSchemaTelemetryEvent bad_len = ev;
    bad_len.contact.length = 999;
    issues.clear();
    JAGE_CHECK(!s::telemetry_to_json(bad_len, encoded, issues) && !issues.empty());

    RichSchemaTelemetryEvent bad_utf8;
    bad_utf8.contact.length = 2;
    bad_utf8.contact.bytes[0] = 0xFF;
    bad_utf8.contact.bytes[1] = 0xFE;
    issues.clear();
    JAGE_CHECK(!s::telemetry_to_json(bad_utf8, encoded, issues) && !issues.empty());

    // Generated C# deduplicates duplicate enum values, writes FixedString via ToString(), writes nested $v, and iterates Buffer via AsReadOnlySpan().
    std::string cs;
    s::docs_telemetry_csharp(cs, true);
    const std::size_t rich_pos = cs.find("public static string ToJson(in RichSchemaTelemetryEvent value)");
    JAGE_CHECK(rich_pos != std::string::npos);
    const std::string rich_block = cs.substr(rich_pos, 1600);
    const std::size_t first_zero = rich_block.find("case 0L:");
    JAGE_CHECK(first_zero != std::string::npos);
    JAGE_CHECK(rich_block.find("case 0L:", first_zero + 8) == std::string::npos);
    JAGE_CHECK(rich_block.find("value.contact.ToString()") != std::string::npos);
    JAGE_CHECK(rich_block.find("w.WriteNumber(\"$v\", 2u);") != std::string::npos);
    JAGE_CHECK(rich_block.find("value.samples.AsReadOnlySpan()") != std::string::npos);
}

enum class HighByteTelemetryEnum : std::uint8_t { Low = 1, High = 200 };
JAGE_ENUM(HighByteTelemetryEnum, {"Low", 1}, {"High", 200});

struct RangeIntTelemetry {
    std::uint8_t small_u8 = 0;
    std::int16_t small_i16 = 0;
    HighByteTelemetryEnum code = HighByteTelemetryEnum::Low;
};
JAGE_SCHEMA_TRAITS_NAMED(RangeIntTelemetry, "RangeIntTelemetry");
JAGE_TELEMETRY_EVENT_IMPL(RangeIntTelemetry, 1) {
    b.category(s::TelemetryCategory::Usage);
    b.doc("Verifies unsigned byte enum >= 128 and integer overflow rejection");
    JAGE_FIELD(small_u8);
    JAGE_FIELD(small_i16);
    JAGE_FIELD(code);
}

JAGE_TEST(telemetry, byte_enum_above_127_and_integer_overflow_refused) {
    RangeIntTelemetry ev{250, -30000, HighByteTelemetryEnum::High};
    j::Value encoded;
    std::vector<s::Issue> issues;
    JAGE_CHECK(s::telemetry_to_json(ev, encoded, issues));
    JAGE_CHECK(encoded.find("code") != nullptr && encoded.find("code")->as_string() == "High");

    RangeIntTelemetry decoded{};
    issues.clear();
    JAGE_CHECK(s::telemetry_from_json(encoded, decoded, issues));
    JAGE_CHECK(decoded.small_u8 == 250 && decoded.small_i16 == -30000 && decoded.code == HighByteTelemetryEnum::High);

    for (const char* bad_json : {
             R"({"$v":1,"small_u8":300,"small_i16":0,"code":"High"})",
             R"({"$v":1,"small_u8":-1,"small_i16":0,"code":"High"})",
             R"({"$v":1,"small_u8":1,"small_i16":40000,"code":"High"})",
             R"({"$v":1,"small_u8":1,"small_i16":-40000,"code":"High"})",
         }) {
        j::Value parsed;
        j::ParseError pe;
        JAGE_CHECK(j::parse(bad_json, parsed, pe));
        RangeIntTelemetry out{};
        issues.clear();
        JAGE_CHECK(!s::telemetry_from_json(parsed, out, issues) && !issues.empty());
    }
}
