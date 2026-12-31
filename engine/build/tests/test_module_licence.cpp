// Licence acceptance of the platform modules: the bounded reader, the refusals, the record, and the folder route that opens no connection (manual 28, "Platform modules").
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "package_fixture.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/tls.hpp"
#include "jage/test/test.hpp"
#include "tool_home_fixture.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;
using namespace tool_home_fixture;
using package_fixture::cli;
using package_fixture::has;

namespace {

std::string last_line(const std::string& text) {
    std::size_t end = text.find_last_not_of("\r\n");
    if (end == std::string::npos) return {};
    const std::size_t start = text.rfind('\n', end);
    return text.substr(start == std::string::npos ? 0 : start + 1, end + 1 - (start == std::string::npos ? 0 : start + 1));
}

}  // namespace

JAGE_TEST(module_licence, the_reader_takes_one_licence_element_with_its_entities_resolved) {
    std::string text, error;
    JAGE_CHECK(b::read_licence_text(manifest(kLicenceXml), kLicenceId, text, error) && text == kLicenceText);
    const std::string all = "<r><!-- <license id=\"x\">a commented copy</license> --><common:license id=\"x\" type=\"text\">A &amp; B &quot;q&quot; &apos;s&apos; &#233;&#x41;</common:license>"
                            "<uses-license ref=\"x\"/></r>";
    JAGE_CHECK(b::read_licence_text(all, "x", text, error) && text == "A & B \"q\" 's' \xc3\xa9" "A");
    JAGE_CHECK(!b::read_licence_text("<r><license id=\"x\">one</license><license id='x'>two</license></r>", "x", text, error) && has(error, "holds 2 licences x, not one"));
    JAGE_CHECK(!b::read_licence_text("<r><license id=\"y\">other</license></r>", "x", text, error) && has(error, "holds no licence x"));
    JAGE_CHECK(!b::read_licence_text("<r><license id=\"x\">a &nbsp; b</license></r>", "x", text, error) && has(error, "&nbsp;, which XML does not define"));
    JAGE_CHECK(!b::read_licence_text("<r><license id=\"x\">a <b>bold</b></license></r>", "x", text, error) && has(error, "holds markup"));
    JAGE_CHECK(!b::read_licence_text("<r><license id=\"x\">" + std::string(b::kLicenceTextMaxBytes + 1, 'a') + "</license></r>", "x", text, error) && has(error, "is over"));
}

JAGE_TEST(module_licence, an_install_without_acceptance_exits_1_and_reads_no_archive) {
    const Fixture fx("licence-none");
    // only the manifest in the folder: the refusal comes before any archive is looked for
    JAGE_CHECK(p::remove_file(p::join(fx.archives, "tool-1.0.zip")) && p::remove_file(p::join(fx.archives, "kit-2.1.tar.gz")));
    const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_EXPORT_HOME", fx.home}, {"JAGE_TOOL_PINS", fx.pins_file}};
    const std::string hash = jage::core::sha256(kLicenceText).hex();
    p::ProcessResult r = cli({"engine", "module", "install", "android", "--archives", fx.archives}, env);
    JAGE_CHECK(r.exit_code == 1 && has(last_line(r.stdout_text), "needs the licence fixture-licence (SHA-256 " + hash + ") accepted: read it with jage engine module licence android, "
                                                                "then pass --accept-licence fixture-licence=<the first 12 hex digits of that hash>"));
    r = cli({"engine", "module", "install", "android", "--archives", fx.archives, "--progress"}, env);
    j::Value last;
    j::ParseError perr;
    JAGE_CHECK(r.exit_code == 1 && j::parse(last_line(r.stdout_text), last, perr) && last.find("ok") != nullptr && !last.find("ok")->as_bool() && has(last.find("error")->as_string(), "--accept-licence"));
    JAGE_CHECK(!p::exists(p::join(fx.tools(), "fx")) && !p::exists(p::join(fx.tools(), "licences.json")) && !p::exists(p::join(fx.home, "downloads")));
    // JAGE_BATCH accepts nothing
    r = cli({"engine", "module", "install", "android", "--archives", fx.archives}, {{"JAGE_EXPORT_HOME", fx.home}, {"JAGE_TOOL_PINS", fx.pins_file}, {"JAGE_BATCH", "1"}});
    JAGE_CHECK(r.exit_code == 1 && !p::exists(p::join(fx.tools(), "licences.json")));
}

JAGE_TEST(module_licence, a_licence_and_an_archive_over_https_name_the_file_and_the_folder_option_where_the_engine_opens_no_such_connection) {
    if (p::tls_available()) return;
    const Fixture fx("licence-https");
    b::ModuleTable t;
    JAGE_CHECK(fx.table(t));
    t.licence_source = "https://127.0.0.1:1/repository.xml";
    std::vector<b::LicenceText> texts;
    std::string error;
    const auto by_hand = [&](std::string_view file) {
        return has(error, p::tls_missing().sentence()) && has(error, "download https://127.0.0.1:1/" + std::string(file) + " with a browser, save it as " + std::string(file) + " in a folder") &&
               has(error, "--archives (jage engine module plan android lists every file)");
    };
    JAGE_CHECK(!b::module_licences(t, fx.home, {}, texts, error) && by_hand("repository.xml"));
    // the part whose licence asks for nothing goes on to its archive
    std::string pins;
    JAGE_CHECK(p::read_text(fx.pins_file, pins));
    for (std::size_t at = 0; (at = pins.find("http://127.0.0.1:9/", at)) != std::string::npos;) pins.replace(at, 19, "https://127.0.0.1:1/");
    b::ModuleTable secure;
    secure.platform = "android";
    JAGE_CHECK(secure.read_pins(pins, error));
    b::ModuleInstallOptions o = fx.options(false);
    o.archives.clear();
    o.parts = {"kit"};
    std::vector<b::ModulePartReport> parts;
    JAGE_CHECK(!b::install_module(secure, o, parts, error) && by_hand("kit-2.1.tar.gz"));
}

JAGE_TEST(module_licence, a_wrong_short_or_foreign_acceptance_is_refused) {
    const Fixture fx("licence-wrong");
    b::ModuleTable t;
    JAGE_CHECK(fx.table(t));
    b::ModuleInstallOptions o = fx.options(false);
    std::vector<b::ModulePartReport> parts;
    std::string error;
    o.accept = {{std::string(kLicenceId), "000000000000"}};
    JAGE_CHECK(!b::install_module(t, o, parts, error) && has(error, "is not the text " + p::join(fx.archives, "repository.xml") + " holds now"));
    o.accept = {{std::string(kLicenceId), prefix_of(kLicenceText).substr(0, 8)}};
    JAGE_CHECK(!b::install_module(t, o, parts, error) && has(error, "at least the first 12 lowercase hex digits"));
    o.accept = {{"fixture-free", prefix_of(kLicenceText)}};
    JAGE_CHECK(!b::install_module(t, o, parts, error) && has(error, "asks for the licence fixture-free"));
    JAGE_CHECK(!p::exists(p::join(fx.tools(), "licences.json")) && !p::exists(p::join(fx.tools(), "fx")));
    // the kit alone asks for no acceptance
    o.accept.clear();
    o.parts = {"kit"};
    JAGE_CHECK(b::install_module(t, o, parts, error) && parts.size() == 1 && parts[0].state == "installed");
}

JAGE_TEST(module_licence, a_changed_text_asks_again_and_the_record_is_the_users_alone) {
    const Fixture fx("licence-changed");
    b::ModuleTable t;
    JAGE_CHECK(fx.table(t));
    std::vector<b::ModulePartReport> parts;
    std::string error;
    JAGE_CHECK(b::install_module(t, fx.options(), parts, error));
    const std::string record = p::join(fx.tools(), "licences.json");
    JAGE_CHECK(p::is_owner_only(record));
    j::Value doc;
    j::ParseError perr;
    std::string text;
    JAGE_CHECK(p::read_text(record, text) && j::parse(text, doc, perr) && doc.find("format")->as_string() == b::kToolLicencesFormat && doc.find("version")->as_int() == 1);
    const j::Value& entry = doc.find("licences")->as_array().at(0);
    JAGE_CHECK(entry.find("id")->as_string() == kLicenceId && entry.find("sha256")->as_string() == jage::core::sha256(kLicenceText).hex() && entry.find("time") != nullptr && entry.find("commit") != nullptr);
    std::vector<b::LicenceText> texts;
    JAGE_CHECK(b::module_licences(t, fx.home, fx.archives, texts, error) && texts.size() == 1 && texts[0].accepted && texts[0].text == kLicenceText);
    // the publisher changes the text: the acceptance no longer holds
    JAGE_CHECK(p::write_text(p::join(fx.archives, "repository.xml"), manifest("Fixture terms, second edition.\n")));
    JAGE_CHECK(b::module_licences(t, fx.home, fx.archives, texts, error) && texts.size() == 1 && !texts[0].accepted);
    // parts in place ask nothing; the tool installed again asks for the new text
    JAGE_CHECK(b::install_module(t, fx.options(false), parts, error) && parts[0].state == "present");
    std::vector<std::string> removed;
    JAGE_CHECK(b::remove_module(t, fx.home, {"tool"}, removed, error));
    JAGE_CHECK(!b::install_module(t, fx.options(false), parts, error) && has(error, jage::core::sha256(std::string_view("Fixture terms, second edition.\n")).hex()));
    b::ModuleInstallOptions o = fx.options(false);
    o.accept = {{std::string(kLicenceId), prefix_of("Fixture terms, second edition.\n")}};
    JAGE_CHECK(b::install_module(t, o, parts, error) && parts[0].state == "installed" && parts[1].state == "present" && p::is_owner_only(record));
}

JAGE_TEST(module_licence, the_folder_route_reads_its_manifest_and_opens_no_connection) {
    const Fixture fx("licence-folder");
    b::ModuleTable t;
    JAGE_CHECK(fx.table(t));
    std::vector<b::LicenceText> texts;
    std::string error;
    // the pins' URLs name a closed loopback port: the folder route succeeds without them, the network route fails on them
    JAGE_CHECK(b::module_licences(t, fx.home, fx.archives, texts, error) && texts.size() == 1 && texts[0].source == p::join(fx.archives, "repository.xml"));
    JAGE_CHECK(!b::module_licences(t, fx.home, {}, texts, error) && has(error, "http://127.0.0.1:9/repository.xml does not download"));
    const p::ProcessResult r = cli({"engine", "module", "licence", "android", "--archives", fx.archives, "--json"}, {{"JAGE_EXPORT_HOME", fx.home}, {"JAGE_TOOL_PINS", fx.pins_file}});
    j::Value v;
    j::ParseError perr;
    JAGE_CHECK(r.exit_code == 0 && j::parse(r.stdout_text, v, perr));
    const j::Value* list = v.find("licences");
    JAGE_CHECK(list != nullptr && list->as_array().size() == 1 && list->as_array()[0].find("text")->as_string() == kLicenceText && !list->as_array()[0].find("accepted")->as_bool());
    std::vector<b::ModulePartReport> parts;
    JAGE_CHECK(b::install_module(t, fx.options(), parts, error) && parts.size() == 2);
}
