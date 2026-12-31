// Shared library panel and library.import command: plain-http refusal with remedies, pinned SHA-256 across panel, editor command, CLI and MCP (manuals 10 and 14).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/library.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;

namespace {

bool has(std::string_view text, std::string_view needle) { return text.find(needle) != std::string_view::npos; }

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> members) {
    j::Object o;
    for (const auto& [k, v] : members) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

struct LibraryFixture {
    jage::test::TempDir temp;
    std::string dir, project, library, pack_hash, pack_rev;

    explicit LibraryFixture(const char* name) : temp(name, false), dir(temp.path()), project(p::join(dir, "project")), library(p::join(dir, "library")) {}

    bool create() {
        std::string err;
        if (!jage::scene::Project::create(project, "libgame", err)) return false;
        const std::string src = p::join(dir, "src");
        if (!p::create_directories(src) || !p::write_text(p::join(src, "hello.txt"), "shared pack content\n")) return false;
        std::vector<std::uint8_t> pack;
        if (!a::pack_folder(src, "kit", "CC0", "test pack", pack, err)) return false;
        a::PackHeader h;
        if (!a::read_pack_header(pack, h, err)) return false;
        pack_rev = h.revision;
        pack_hash = jage::core::sha256(pack).hex();
        std::string staged;
        return a::library_publish(library, pack, staged, err) && a::library_approve(library, "kit", pack_rev, err);
    }
};

std::string collect_text(const jage::ui::Element& e) {
    std::string out = e.text();
    for (const std::unique_ptr<jage::ui::Element>& c : e.children()) {
        const std::string sub = collect_text(*c);
        if (!sub.empty()) {
            if (!out.empty()) out += '\n';
            out += sub;
        }
    }
    return out;
}

void rebuild(ed::Session& s, ed::Panel& panel, jage::ui::Document& doc) {
    doc.root().clear_children();
    panel.build(s, doc.root());
    panel.dirty = false;
}

void set_field(jage::ui::Element& root, std::string_view id, std::string_view value) {
    jage::ui::Element* e = root.find(id);
    JAGE_CHECK(e != nullptr);
    if (e != nullptr) {
        e->set_text(value);
        if (e->on_change) e->on_change(*e);
    }
}

void click_button(jage::ui::Element& root, std::string_view id) {
    jage::ui::Element* e = root.find(id);
    JAGE_CHECK(e != nullptr && static_cast<bool>(e->on_click));
    if (e != nullptr && e->on_click) e->on_click(*e);
}

bool check_plain_http_refusal(std::string_view text) {
    return has(text, "plain http to another machine") && has(text, "--tls-p12") && (has(text, "SHA-256") || has(text, "sha256"));
}

}  // namespace

JAGE_TEST(panels, library_panel_refuses_plain_http_with_both_remedies_and_accepts_pinned_sha256) {
    LibraryFixture f("lib-panel");
    JAGE_CHECK(f.create());
    ed::Session s;
    s.autosave_enabled = false;
    std::string err;
    JAGE_CHECK(s.open_project(f.project, err));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("library");
    JAGE_CHECK(panel != nullptr);
    jage::ui::Document doc;
    rebuild(s, *panel, doc);
    JAGE_CHECK(doc.root().find("library-url") != nullptr && doc.root().find("library-sha256") != nullptr);

    // plain http to another machine without a pin: panel refuses with reason and both ways out
    set_field(doc.root(), "library-url", "http://library.invalid/library");
    rebuild(s, *panel, doc);
    const std::string plain_text = collect_text(doc.root());
    std::printf("  panel plain-http text: %s\n", plain_text.c_str());
    JAGE_CHECK(check_plain_http_refusal(plain_text));

    // entering a pin lifts the plain-http refusal (fetch attempt fails instead) and clearing it restores the refusal
    set_field(doc.root(), "library-sha256", f.pack_hash);
    rebuild(s, *panel, doc);
    const std::string lifted_text = collect_text(doc.root());
    std::printf("  panel plain-http with pin text: %s\n", lifted_text.c_str());
    JAGE_CHECK(!has(lifted_text, "plain http to another machine") && doc.root().find("library-error") != nullptr);
    set_field(doc.root(), "library-sha256", "");
    rebuild(s, *panel, doc);
    JAGE_CHECK(check_plain_http_refusal(collect_text(doc.root())));

    // local library with wrong pin refused, true uppercase pin imports into assets/library/kit
    set_field(doc.root(), "library-url", f.library);
    rebuild(s, *panel, doc);
    const std::string wrong = jage::core::sha256(std::string_view("wrong pack")).hex();
    set_field(doc.root(), "library-sha256", wrong);
    rebuild(s, *panel, doc);
    click_button(doc.root(), "library-import-kit");
    rebuild(s, *panel, doc);
    const std::string mismatch_text = collect_text(doc.root());
    std::printf("  panel wrong-pin text: %s\n", mismatch_text.c_str());
    JAGE_CHECK(has(mismatch_text, "differs from the pinned SHA-256") && !p::exists(p::join(f.project, "assets/library/kit/hello.txt")));

    std::string upper = f.pack_hash;
    for (char& c : upper) if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
    set_field(doc.root(), "library-sha256", upper);
    rebuild(s, *panel, doc);
    click_button(doc.root(), "library-import-kit");
    rebuild(s, *panel, doc);
    const std::string ok_text = collect_text(doc.root());
    std::printf("  panel pinned-ok text: %s\n", ok_text.c_str());
    JAGE_CHECK(has(ok_text, "imported kit") && p::exists(p::join(f.project, "assets/library/kit/hello.txt")));
    std::string prov;
    JAGE_CHECK(p::read_text(p::join(f.project, "assets/library/kit/.provenance.json"), prov) && has(prov, f.pack_hash));
    s.shutdown();
}

JAGE_TEST(panels, library_import_editor_command_refuses_plain_http_and_takes_pinned_sha256) {
    LibraryFixture f("lib-cmd");
    JAGE_CHECK(f.create());
    ed::Session s;
    s.autosave_enabled = false;
    std::string err;
    JAGE_CHECK(s.open_project(f.project, err));
    const ed::CommandResult plain = s.run("library.import", obj({{"url", j::Value("http://library.invalid/library")}, {"name", j::Value("kit")}}));
    std::printf("  cmd plain-http: ok=%d err=%s\n", plain.ok ? 1 : 0, plain.error.c_str());
    JAGE_CHECK(!plain.ok && check_plain_http_refusal(plain.error));
    const std::string wrong = jage::core::sha256(std::string_view("wrong pack")).hex();
    const ed::CommandResult bad = s.run("library.import", obj({{"url", j::Value(f.library)}, {"name", j::Value("kit")}, {"sha256", j::Value(wrong)}}));
    JAGE_CHECK(!bad.ok && has(bad.error, "differs from the pinned SHA-256"));
    const ed::CommandResult good = s.run("library.import", obj({{"url", j::Value(f.library)}, {"name", j::Value("kit")}, {"sha256", j::Value(f.pack_hash)}}));
    JAGE_CHECK(good.ok && good.value.find("name") != nullptr && good.value.find("name")->as_string() == "kit" && good.value.find("sha256") != nullptr && good.value.find("sha256")->as_string() == f.pack_hash);
    JAGE_CHECK(p::exists(p::join(f.project, "assets/library/kit/hello.txt")));
    s.shutdown();
}

JAGE_TEST(panels, library_import_cli_twin_refuses_plain_http_and_takes_pinned_sha256) {
    LibraryFixture f("lib-cli");
    JAGE_CHECK(f.create());
    p::ProcessResult r;
    const std::vector<std::string_view> plain_args = {"edit", "library.import", "--project", f.project, "url=http://library.invalid/library", "name=kit"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, plain_args, r) && r.exit_code != 0);
    const std::string plain_out = r.stdout_text + r.stderr_text;
    std::printf("  cli plain-http exit=%d out=%s\n", r.exit_code, plain_out.c_str());
    JAGE_CHECK(check_plain_http_refusal(plain_out));

    const std::string url_arg = "url=" + f.library;
    const std::string wrong_arg = "sha256=" + jage::core::sha256(std::string_view("wrong pack")).hex();
    const std::vector<std::string_view> bad_args = {"edit", "library.import", "--project", f.project, url_arg, "name=kit", wrong_arg};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, bad_args, r) && r.exit_code != 0 && has(r.stdout_text + r.stderr_text, "differs from the pinned SHA-256"));

    const std::string good_arg = "sha256=" + f.pack_hash;
    const std::vector<std::string_view> good_args = {"edit", "library.import", "--project", f.project, url_arg, "name=kit", good_arg};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, good_args, r) && r.exit_code == 0 && p::exists(p::join(f.project, "assets/library/kit/hello.txt")));
}

JAGE_TEST(panels, library_import_mcp_twin_refuses_plain_http_and_takes_pinned_sha256) {
    LibraryFixture f("lib-mcp");
    JAGE_CHECK(f.create());
    ed::Session s;
    s.autosave_enabled = false;
    std::string err;
    JAGE_CHECK(s.open_project(f.project, err));
    ed::McpAllowance allowance;
    allowance.read.push_back(f.library);
    ed::McpServer mcp(s, ed::ToolSurface::Full, allowance);
    const std::string tools = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    JAGE_CHECK(has(tools, "\"name\":\"library.import\"") && ed::channel_class("library.import") == ed::ChannelClass::Full);

    const std::string plain = mcp.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"library.import","arguments":{"url":"http://library.invalid/library","name":"kit"}}})");
    std::printf("  mcp plain-http: %s\n", plain.c_str());
    JAGE_CHECK(has(plain, "\"isError\":true") && check_plain_http_refusal(plain));

    // a library folder outside the server's folders is refused before anything is read
    const std::string good_call = j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(5)}, {"method", j::Value("tools/call")},
                                                {"params", obj({{"name", j::Value("library.import")}, {"arguments", obj({{"url", j::Value(f.library)}, {"name", j::Value("kit")}, {"sha256", j::Value(f.pack_hash)}})}})}}));
    ed::McpServer narrow(s);
    const std::string outside = narrow.handle(good_call);
    std::printf("  mcp folder outside: %s\n", outside.c_str());
    JAGE_CHECK(has(outside, "\"isError\":true") && has(outside, "lies outside the folders") && !p::exists(p::join(f.project, "assets/library/kit/hello.txt")));

    const std::string wrong = jage::core::sha256(std::string_view("wrong pack")).hex();
    const std::string bad_req = j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(3)}, {"method", j::Value("tools/call")},
                                              {"params", obj({{"name", j::Value("library.import")}, {"arguments", obj({{"url", j::Value(f.library)}, {"name", j::Value("kit")}, {"sha256", j::Value(wrong)}})}})}}));
    const std::string bad = mcp.handle(bad_req);
    JAGE_CHECK(has(bad, "\"isError\":true") && has(bad, "differs from the pinned SHA-256"));

    const std::string good_req = j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(4)}, {"method", j::Value("tools/call")},
                                               {"params", obj({{"name", j::Value("library.import")}, {"arguments", obj({{"url", j::Value(f.library)}, {"name", j::Value("kit")}, {"sha256", j::Value(f.pack_hash)}})}})}}));
    const std::string good = mcp.handle(good_req);
    JAGE_CHECK(!has(good, "\"isError\":true") && has(good, f.pack_hash) && p::exists(p::join(f.project, "assets/library/kit/hello.txt")));
    s.shutdown();
}
