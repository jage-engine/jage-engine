// Localisation panel and loc.* editor commands (manual 12, "The editor: Localisation panel").
#include <memory>
#include <string>
#include <string_view>

#include "jage/assets/audio.hpp"
#include "jage/audio/voice_over.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/text/localization.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;

namespace {

void click(jage::ui::Element& root, std::string_view name) {
    jage::ui::Element* e = root.find(name);
    JAGE_CHECK(e != nullptr);
    if (e != nullptr && e->on_click) e->on_click(*e);
}

void set_field(jage::ui::Element& root, std::string_view name, std::string_view value) {
    jage::ui::Element* e = root.find(name);
    JAGE_CHECK(e != nullptr);
    if (e != nullptr) {
        e->set_text(value);
        if (e->on_text_changed) e->on_text_changed(*e);
        if (e->on_change) e->on_change(*e);
    }
}

std::string text_of(const jage::ui::Element& root, std::string_view name) {
    const jage::ui::Element* e = root.find(name);
    return e != nullptr ? e->text() : std::string();
}

}  // namespace

JAGE_TEST(localisation, localisation_panel_edits_tables_languages_terms_rename_validate_and_csv) {
    const jage::test::TempDir tmp("editor-localisation");
    const std::string proj = tmp.child("project");
    std::string err;
    JAGE_CHECK(jage::scene::Project::create(proj, "locgame", err));

    // Standard .xml UI markup referencing hud.hint and a missing term exercises Scan Usages and Rename.
    JAGE_CHECK(p::create_directories(p::join(proj, "assets/ui")));
    const std::string hud_path = p::join(proj, "assets/ui/hud.xml");
    JAGE_CHECK(p::write_text(hud_path, "<UI><Label name=\"h\" loc=\"hud.hint\"/><Label name=\"m\" loc=\"hud.missing\"/></UI>\n"));

    ed::Session s;
    s.autosave_enabled = false;
    const std::string cmd_log = tmp.child("commands.jsonl");
    s.set_command_log(cmd_log);
    JAGE_CHECK(s.open_project(proj, err));

    JAGE_CHECK(ed::panel_info("localisation") != nullptr && ed::panel_info("localisation")->title == "Localisation");
    std::unique_ptr<ed::Panel> panel = ed::make_panel("localisation");
    JAGE_CHECK(panel != nullptr && panel->id() == "localisation");

    auto doc = std::make_unique<jage::ui::Document>();
    const auto rebuild = [&] {
        doc = std::make_unique<jage::ui::Document>();
        panel->build(s, doc->root());
        panel->built_version = s.version();
        panel->dirty = false;
    };

    // 1. Empty state offers Create Localisation Tables and loc.status reports exists=false.
    const ed::CommandResult st0 = s.run("loc.status", j::Value(j::Object{}));
    JAGE_CHECK(st0.ok && st0.value.find("exists") != nullptr && !st0.value.find("exists")->as_bool());
    rebuild();
    JAGE_CHECK(doc->root().find("loc-create-btn") != nullptr);

    // 2. Create tables through the panel button -> creates localization/source.json and en.json.
    set_field(doc->root(), "loc-create-lang", "en");
    set_field(doc->root(), "loc-create-name", "English");
    click(doc->root(), "loc-create-btn");
    rebuild();
    JAGE_CHECK(p::exists(p::join(proj, "localization/source.json")) && p::exists(p::join(proj, "localization/en.json")));
    JAGE_CHECK(doc->root().find("loc-lang-en") != nullptr);

    // 3. Add German and French through the panel, and add two terms (hud.hint and hud.unused).
    set_field(doc->root(), "loc-add-lang-code", "de");
    set_field(doc->root(), "loc-add-lang-name", "German");
    click(doc->root(), "loc-add-lang-btn");
    rebuild();
    set_field(doc->root(), "loc-add-lang-code", "fr");
    set_field(doc->root(), "loc-add-lang-name", "French");
    click(doc->root(), "loc-add-lang-btn");
    rebuild();
    JAGE_CHECK(doc->root().find("loc-lang-de") != nullptr && doc->root().find("loc-remove-lang-de") != nullptr);

    set_field(doc->root(), "loc-new-term", "hud.hint");
    set_field(doc->root(), "loc-new-text", "Hold Space");
    click(doc->root(), "loc-add-term-btn");
    rebuild();
    JAGE_CHECK(doc->root().find("loc-term-hud.hint") != nullptr);
    JAGE_CHECK(text_of(doc->root(), "loc-detail-title") == "hud.hint");

    // 4. Typing into translation fields writes nothing to disk until Save Term; Refresh warns and keeps draft once.
    std::string de_before;
    JAGE_CHECK(p::read_text(p::join(proj, "localization/de.json"), de_before));
    set_field(doc->root(), "loc-meta-desc", "Spin hint");
    set_field(doc->root(), "loc-meta-category", "HUD");
    set_field(doc->root(), "loc-meta-max-length", "40");
    set_field(doc->root(), "loc-value-de", "Leertaste halten");
    std::string de_after_typing;
    JAGE_CHECK(p::read_text(p::join(proj, "localization/de.json"), de_after_typing));
    JAGE_CHECK(de_after_typing == de_before);

    click(doc->root(), "loc-refresh-btn");
    rebuild();
    JAGE_CHECK(text_of(doc->root(), "loc-value-de") == "Leertaste halten");
    JAGE_CHECK(text_of(doc->root(), "loc-status").find("Unsaved edits kept") != std::string::npos);

    // Atomic Save Term writes metadata + de in one command log entry and skips blank fr without polluting fr.json.
    const std::string log_before_save = s.command_log_text();
    click(doc->root(), "loc-save-btn");
    rebuild();
    const std::string log_after_save = s.command_log_text();
    std::size_t save_lines = 0;
    for (std::size_t i = log_before_save.size(); i < log_after_save.size(); ++i)
        if (log_after_save[i] == '\n') ++save_lines;
    JAGE_CHECK(save_lines == 1);

    jage::text::LocalizationSource loaded;
    JAGE_CHECK(loaded.load(p::join(proj, "localization"), err));
    JAGE_CHECK(loaded.term("hud.hint") != nullptr && loaded.term("hud.hint")->description == "Spin hint" &&
               loaded.term("hud.hint")->category == "HUD" && loaded.term("hud.hint")->max_length == 40);
    JAGE_CHECK(loaded.table("de") != nullptr && loaded.table("de")->find("hud.hint") != nullptr &&
               loaded.table("de")->find("hud.hint")->value == "Leertaste halten");
    JAGE_CHECK(loaded.table("fr") != nullptr && loaded.table("fr")->find("hud.hint") == nullptr);

    // 5. Add a second unused term and exercise the filter bar.
    set_field(doc->root(), "loc-new-term", "hud.unused");
    set_field(doc->root(), "loc-new-text", "Unused");
    click(doc->root(), "loc-add-term-btn");
    rebuild();
    JAGE_CHECK(doc->root().find("loc-term-hud.unused") != nullptr);

    set_field(doc->root(), "loc-filter", "leertaste");
    rebuild();
    JAGE_CHECK(doc->root().find("loc-term-hud.hint") != nullptr && doc->root().find("loc-term-hud.unused") == nullptr);
    set_field(doc->root(), "loc-filter", "");
    rebuild();

    // 6. Validate and Scan Usages report hud.missing and hud.unused from assets/ui/hud.xml.
    click(doc->root(), "loc-scan-btn");
    rebuild();
    JAGE_CHECK(doc->root().find("loc-report") != nullptr);
    JAGE_CHECK(text_of(doc->root(), "loc-missing-terms").find("hud.missing") != std::string::npos);
    JAGE_CHECK(text_of(doc->root(), "loc-unused-terms").find("hud.unused") != std::string::npos);

    // 7. Rename hud.hint -> hud.speed through the panel and verify assets/ui/hud.xml is rewritten.
    click(doc->root(), "loc-term-hud.hint");
    rebuild();
    set_field(doc->root(), "loc-rename-to", "hud.speed");
    click(doc->root(), "loc-rename-btn");
    rebuild();
    JAGE_CHECK(doc->root().find("loc-term-hud.speed") != nullptr && doc->root().find("loc-term-hud.hint") == nullptr);
    std::string hud_text;
    JAGE_CHECK(p::read_text(hud_path, hud_text) && hud_text.find("loc=\"hud.speed\"") != std::string::npos && hud_text.find("loc=\"hud.hint\"") == std::string::npos);

    // 8. Delete hud.unused through the panel.
    click(doc->root(), "loc-term-hud.unused");
    rebuild();
    click(doc->root(), "loc-delete-btn");
    rebuild();
    JAGE_CHECK(doc->root().find("loc-term-hud.unused") == nullptr);

    // 9. Export and import CSV using a relative path below the project (never CWD).
    const ed::CommandResult exp = s.run("loc.export", j::Value(j::Object{{"file", j::Value("exports/terms.csv")}}));
    JAGE_CHECK(exp.ok && p::exists(p::join(proj, "exports/terms.csv")));
    std::string csv;
    JAGE_CHECK(p::read_text(p::join(proj, "exports/terms.csv"), csv) && csv.find("hud.speed") != std::string::npos);
    csv += "hud.score,text,Score label,Score,Punkte,\n";
    JAGE_CHECK(p::write_text(p::join(proj, "exports/terms.csv"), csv));
    const ed::CommandResult imp_dry = s.run("loc.import", j::Value(j::Object{{"file", j::Value("exports/terms.csv")}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(imp_dry.ok && imp_dry.value.find("added") != nullptr && imp_dry.value.find("added")->as_array().size() == 1);
    const ed::CommandResult imp_apply = s.run("loc.import", j::Value(j::Object{{"file", j::Value("exports/terms.csv")}, {"dry_run", j::Value(false)}}));
    JAGE_CHECK(imp_apply.ok);
    const ed::CommandResult st_after = s.run("loc.status", j::Value(j::Object{}));
    JAGE_CHECK(st_after.ok && st_after.value.find("terms")->as_array().size() == 2);

    // 10. Base language removal is refused; removing a non-base language prunes it from remaining languages' fallbacks.
    {
        jage::text::LocalizationSource fb_src;
        JAGE_CHECK(fb_src.load(p::join(proj, "localization"), err));
        for (auto& l : fb_src.languages) if (l.code == "fr") l.fallbacks.push_back("de");
        JAGE_CHECK(fb_src.save(p::join(proj, "localization"), err));
    }
    const ed::CommandResult rm_base = s.run("loc.remove_language", j::Value(j::Object{{"code", j::Value("en")}}));
    JAGE_CHECK(!rm_base.ok);
    click(doc->root(), "loc-remove-lang-de");
    rebuild();
    JAGE_CHECK(doc->root().find("loc-lang-de") == nullptr && !p::exists(p::join(proj, "localization/de.json")));
    {
        jage::text::LocalizationSource fb_after;
        JAGE_CHECK(fb_after.load(p::join(proj, "localization"), err));
        JAGE_CHECK(fb_after.language("fr") != nullptr && fb_after.language("fr")->fallbacks.empty());
    }

    // 11. All ten loc.* commands are Checked: relative in-project export/import paths pass, outside paths are refused.
    for (const char* tool : {"loc.status", "loc.create", "loc.add_language", "loc.remove_language", "loc.set", "loc.remove", "loc.rename", "loc.validate", "loc.export", "loc.import"})
        JAGE_CHECK(ed::channel_class(tool) == ed::ChannelClass::Checked);
    JAGE_CHECK(ed::full_surface_reason("loc.export", j::Value(j::Object{{"file", j::Value("exports/terms.csv")}})).empty());
    JAGE_CHECK(ed::full_surface_reason("loc.import", j::Value(j::Object{{"file", j::Value("exports/terms.csv")}})).empty());
    JAGE_CHECK(!ed::full_surface_reason("loc.export", j::Value(j::Object{{"file", j::Value("../outside.csv")}})).empty());
    JAGE_CHECK(!ed::full_surface_reason("loc.import", j::Value(j::Object{{"file", j::Value("/tmp/outside.csv")}})).empty());

    // 12. Command log recorded mutating commands (not status/validate/export) and replays cleanly in a fresh project.
    const std::string recorded = s.command_log_text();
    JAGE_CHECK(recorded.find("\"loc.create\"") != std::string::npos && recorded.find("\"loc.set\"") != std::string::npos &&
               recorded.find("\"loc.rename\"") != std::string::npos && recorded.find("\"loc.import\"") != std::string::npos);
    JAGE_CHECK(recorded.find("\"loc.status\"") == std::string::npos && recorded.find("\"loc.validate\"") == std::string::npos &&
               recorded.find("\"loc.export\"") == std::string::npos);
    s.set_command_log("");
    s.close_project();
    s.shutdown();

    const std::string proj_replay = tmp.child("project-replay");
    JAGE_CHECK(jage::scene::Project::create(proj_replay, "locgame", err));
    JAGE_CHECK(p::create_directories(p::join(proj_replay, "assets/ui")));
    JAGE_CHECK(p::create_directories(p::join(proj_replay, "exports")));
    JAGE_CHECK(p::write_text(p::join(proj_replay, "assets/ui/hud.xml"), "<UI><Label name=\"h\" loc=\"hud.hint\"/></UI>\n"));
    JAGE_CHECK(p::write_text(p::join(proj_replay, "exports/terms.csv"), csv));
    ed::Session s_rep;
    s_rep.autosave_enabled = false;
    JAGE_CHECK(s_rep.open_project(proj_replay, err));
    std::size_t applied = 0;
    JAGE_CHECK(s_rep.replay(cmd_log, applied, err) && applied >= 9);
    jage::text::LocalizationSource replayed;
    JAGE_CHECK(replayed.load(p::join(proj_replay, "localization"), err));
    JAGE_CHECK(replayed.term("hud.speed") != nullptr && replayed.term("hud.score") != nullptr && replayed.language("de") == nullptr);
    s_rep.close_project();
    s_rep.shutdown();
}

// Voices (manual 12, "Voices"): files bound by their names, the coverage per language, a changed text, the speaker, the track and the line heard in the editor.
JAGE_TEST(localisation, voices_bind_by_name_report_their_gaps_and_play) {
    const jage::test::TempDir tmp("editor-voices");
    const std::string proj = tmp.child("project");
    std::string err;
    JAGE_CHECK(jage::scene::Project::create(proj, "voices", err));
    jage::assets::AudioClip clip;
    clip.sample_rate = 16000;
    clip.channels = 1;
    for (int i = 0; i < 16000; ++i) clip.samples.push_back(i < 1600 || i > 12800 ? 0.0f : static_cast<float>(i % 100 < 50 ? 0.3 : -0.3));
    for (const char* f : {"voice/en/greet.wav", "voice/de/greet.wav", "voice/en/lost.wav"}) {
        const std::string full = p::join(proj, "assets/" + std::string(f));
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(full))) && p::write_file(full, jage::assets::encode_wav(clip)));
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(proj, err));
    const auto run = [&](const char* name, j::Object args) { return s.run(name, j::Value(std::move(args))); };
    JAGE_CHECK(run("loc.create", {{"base_language", j::Value("en")}}).ok && run("loc.add_language", {{"code", j::Value("de")}}).ok);
    JAGE_CHECK(run("loc.set", {{"term", j::Value("greet")}, {"translations", j::Value(j::Object{{"en", j::Value("Welcome aboard.")}, {"de", j::Value("Willkommen an Bord.")}})}}).ok);
    JAGE_CHECK(run("loc.set", {{"term", j::Value("names/mara")}, {"language", j::Value("en")}, {"text", j::Value("Mara")}}).ok);

    std::unique_ptr<ed::Panel> panel = ed::make_panel("localisation");
    auto doc = std::make_unique<jage::ui::Document>();
    const auto rebuild = [&] { doc = std::make_unique<jage::ui::Document>(); panel->build(s, doc->root()); };
    const auto shows = [&](const char* name, const char* words) { const jage::ui::Element* e = doc->root().find(name); return e != nullptr && e->text().find(words) != std::string::npos; };
    rebuild();
    click(doc->root(), "loc-voices-btn");
    rebuild();
    JAGE_CHECK(shows("loc-voice-language-en", "0 of 0 lines"));
    click(doc->root(), "loc-voice-scan-btn");
    rebuild();
    JAGE_CHECK(shows("loc-voice-language-en", "1 of 1 lines") && shows("loc-voice-language-de", "1 of 1 lines") && shows("loc-status", "2 clips bound"));
    const auto issues = [&] { return j::write(*run("loc.voice.report", {}).value.find("issues")); };
    const std::string dir_above(p::parent_path(proj));
    JAGE_CHECK(issues().find("no_line") != std::string::npos && issues().find("voice/en/lost.wav") != std::string::npos);

    // a tool's pattern or clip stays below assets/
    JAGE_CHECK(!run("loc.voice.report", {{"pattern", j::Value("../../../{language}")}}).ok && !run("loc.voice.report", {{"pattern", j::Value(dir_above + "/{language}/{term}")}}).ok);
    JAGE_CHECK(!run("loc.voice.scan", {{"pattern", j::Value("../{language}/{term}")}}).ok && !run("loc.voice.bind", {{"term", j::Value("greet")}, {"language", j::Value("en")}, {"clip", j::Value("../assets.manifest.json")}}).ok);

    // the speaker through the panel; a renamed name stays the speaker
    click(doc->root(), "loc-term-greet");
    rebuild();
    set_field(doc->root(), "loc-voice-speaker", "names/mara");
    click(doc->root(), "loc-voice-speaker-btn");
    JAGE_CHECK(run("loc.rename", {{"from", j::Value("names/mara")}, {"to", j::Value("names/captain")}}).ok);
    jage::text::LocalizationSource src;
    JAGE_CHECK(src.load(p::join(proj, "localization"), err) && src.term("greet")->speaker == "names/captain" && src.term("greet")->voiced && src.table("de")->find("greet")->voice.clip == "voice/de/greet.wav");

    // a text that changes leaves its recording behind until somebody binds it again
    JAGE_CHECK(run("loc.set", {{"term", j::Value("greet")}, {"language", j::Value("de")}, {"text", j::Value("Komm an Bord.")}}).ok && issues().find("outdated") != std::string::npos);
    rebuild();
    JAGE_CHECK(shows("loc-voice-label-de", "text changed"));
    click(doc->root(), "loc-voice-bind-de");
    JAGE_CHECK(issues().find("outdated") == std::string::npos);

    // the track a game gets, and the line said by the editor's engine
    const ed::CommandResult track = run("loc.voice.track", {{"term", j::Value("greet")}, {"language", j::Value("de")}});
    JAGE_CHECK(track.ok && track.value.find("cues")->as_array().size() == 1 && !track.value.find("visemes")->as_array().empty());
    JAGE_CHECK(!run("loc.voice.track", {{"term", j::Value("names/captain")}}).ok && !run("loc.voice.play", {{"term", j::Value("nobody")}}).ok);
    jage::audio::EngineDesc offline;
    offline.device = "offline";
    JAGE_CHECK(jage::audio::engine().start(offline, err));
    click(doc->root(), "loc-voice-play-de");
    const std::vector<jage::audio::LineState> lines = jage::audio::engine().voice_over().lines();
    JAGE_CHECK(lines.size() == 1 && lines[0].term == "greet" && lines[0].speaker == "Mara" && lines[0].language == "de");
    JAGE_CHECK(run("loc.voice.play", {{"stop", j::Value(true)}}).value.find("lines")->as_array().empty());
    jage::audio::engine().stop();

    // the clip goes and the line stays one to record
    JAGE_CHECK(run("loc.voice.bind", {{"term", j::Value("greet")}, {"language", j::Value("de")}, {"clip", j::Value("")}}).ok);
    const auto unrecorded = [&] { return j::write(*run("loc.voice.report", {{"language", j::Value("de")}}).value.find("issues")).find("no_clip") != std::string::npos; };
    JAGE_CHECK(unrecorded() && run("edit.undo", {}).ok && !unrecorded());
    for (const char* tool : {"loc.voice.report", "loc.voice.scan", "loc.voice.bind", "loc.voice.track", "loc.voice.play"}) JAGE_CHECK(ed::channel_class(tool) == ed::ChannelClass::Checked);
    s.close_project();
    s.shutdown();
}

JAGE_TEST(localisation, rename_guards_open_documents_bounds_symlinks_and_handles_subfolder_sources) {
    const jage::test::TempDir tmp("editor-localisation-guard");
    const std::string proj = tmp.child("project");
    const std::string outside = tmp.child("outside");
    std::string err;
    JAGE_CHECK(p::create_directories(outside));
    JAGE_CHECK(jage::scene::Project::create(proj, "locguard", err));

    // Create a saved scene containing "loc:hud.hint", then dirty it with an unsaved entity.
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(proj, err) && s.open_scene("main", err) != nullptr);
    const ed::CommandResult ent = s.run("entity.create", j::Value(j::Object{{"name", j::Value("loc:hud.hint")}}));
    JAGE_CHECK(ent.ok);
    const std::string eid = ent.value.find("created")->as_string();
    JAGE_CHECK(s.run("scene.save", j::Value(j::Object{})).ok && !s.active()->dirty);
    JAGE_CHECK(s.run("entity.create", j::Value(j::Object{{"name", j::Value("UnsavedProp")}})).ok);
    JAGE_CHECK(s.run("loc.create", j::Value(j::Object{{"base_language", j::Value("en")}})).ok);
    JAGE_CHECK(s.run("loc.set", j::Value(j::Object{{"term", j::Value("hud.hint")}, {"language", j::Value("en")}, {"text", j::Value("Hint")}})).ok);

    // Dirty open scene: loc.rename refuses before touching tables or scene files.
    JAGE_CHECK(s.active() != nullptr && s.active()->dirty);
    const ed::CommandResult ren_dirty = s.run("loc.rename", j::Value(j::Object{{"from", j::Value("hud.hint")}, {"to", j::Value("hud.speed")}}));
    JAGE_CHECK(!ren_dirty.ok && ren_dirty.error.find("main") != std::string::npos);

    // Save scene so it is clean: loc.rename succeeds, reloads main in memory, and check_disk asks nothing.
    JAGE_CHECK(s.run("scene.save", j::Value(j::Object{})).ok && !s.active()->dirty);
    bool reload_asked = false;
    s.ask_reload = [&](const std::string&, bool) { reload_asked = true; return ed::ReloadAnswer::KeepMine; };
    const ed::CommandResult ren_clean = s.run("loc.rename", j::Value(j::Object{{"from", j::Value("hud.hint")}, {"to", j::Value("hud.speed")}}));
    JAGE_CHECK(ren_clean.ok);
    // the scene was read again, so Undo does not reach the rename: the answer says so and names the way back
    JAGE_CHECK(ren_clean.value.find("undo") != nullptr && !ren_clean.value.find("undo")->as_bool() && j::write(ren_clean.value).find("Rename hud.speed to hud.hint to go back") != std::string::npos);
    s.check_disk();
    JAGE_CHECK(!reload_asked && !s.active()->dirty);
    const ed::CommandResult inspect = s.run("entity.show", j::Value(j::Object{{"id", j::Value(eid)}}));
    JAGE_CHECK(inspect.ok && j::write(inspect.value).find("loc:hud.speed") != std::string::npos);

    // Symlink escape refusal for export and sub-folder source writes.
    JAGE_CHECK(p::create_directory_link(outside, p::join(proj, "out_link")));
    const ed::CommandResult exp_esc = s.run("loc.export", j::Value(j::Object{{"file", j::Value("out_link/escape.csv")}}));
    JAGE_CHECK(!exp_esc.ok && !p::exists(p::join(outside, "escape.csv")));
    JAGE_CHECK(p::create_directory_link(outside, p::join(proj, "localization/escape_src")));
    const ed::CommandResult src_esc = s.run("loc.create", j::Value(j::Object{{"source", j::Value("escape_src")}, {"base_language", j::Value("en")}}));
    JAGE_CHECK(!src_esc.ok && !p::exists(p::join(outside, "source.json")));

    // Invalid project setting "localization": "text" is refused because runtime/build load only localization/.
    s.project()->settings().as_object().emplace_back("localization", j::Value("text"));
    const ed::CommandResult bad_setting = s.run("loc.status", j::Value(j::Object{}));
    JAGE_CHECK(!bad_setting.ok && bad_setting.error.find("localization/") != std::string::npos);
    s.close_project();
    s.shutdown();

    // Sub-folder-only project: localization/gameplay/source.json is discovered and shown instead of empty state.
    const std::string proj_sub = tmp.child("project-sub");
    JAGE_CHECK(jage::scene::Project::create(proj_sub, "locsub", err));
    {
        jage::text::LocalizationSource sub;
        sub.base_language = "en";
        (void)sub.add_language("en", "English");
        (void)sub.define("gameplay.ready");
        sub.table("en")->entry("gameplay.ready").value = "Ready";
        JAGE_CHECK(sub.save(p::join(proj_sub, "localization/gameplay"), err));
    }
    JAGE_CHECK(p::create_directories(p::join(proj_sub, "assets/ui")));
    JAGE_CHECK(p::write_text(p::join(proj_sub, "assets/ui/hud.xml"), "<UI><Label name=\"r\" loc=\"gameplay.ready\"/></UI>\n"));

    ed::Session s_sub;
    s_sub.autosave_enabled = false;
    JAGE_CHECK(s_sub.open_project(proj_sub, err));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("localisation");
    jage::ui::Document doc;
    panel->build(s_sub, doc.root());
    JAGE_CHECK(doc.root().find("loc-create-btn") == nullptr && doc.root().find("loc-term-gameplay.ready") != nullptr);
    const ed::CommandResult val_sub = s_sub.run("loc.validate", j::Value(j::Object{{"source", j::Value("gameplay")}, {"scan", j::Value(true)}}));
    JAGE_CHECK(val_sub.ok && val_sub.value.find("missing_terms")->as_array().empty());
    s_sub.close_project();
    s_sub.shutdown();
}

JAGE_TEST(commands, loc_editor_commands_preserve_written_language_file_code) {
    const jage::test::TempDir tmp("loc-written-code");
    const std::string proj = tmp.child("project");
    std::string err;
    JAGE_CHECK(jage::scene::Project::create(proj, "loccode", err));
    const std::string loc_dir = p::join(proj, "localization");
    JAGE_CHECK(p::create_directories(loc_dir));
    {
        jage::text::LocalizationSource src;
        src.base_language = "en";
        (void)src.add_language("en", "English");
        jage::text::LanguageDefinition& us = src.add_language("en_US", "English (US)");
        us.code = "en_US";
        (void)src.define("greeting");
        src.table("en")->entry("greeting").value = "Hello";
        src.table("en_US")->entry("greeting").value = "Hi";
        JAGE_CHECK(src.save(loc_dir, err));
    }
    JAGE_CHECK(p::exists(p::join(loc_dir, "en_US.json")) && !p::exists(p::join(loc_dir, "en-US.json")));

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(proj, err));

    const ed::CommandResult set_r = s.run("loc.set", j::Value(j::Object{
        {"term", j::Value("greeting")},
        {"language", j::Value("en_US")},
        {"text", j::Value("Howdy")},
    }));
    JAGE_CHECK(set_r.ok);
    std::string us_text;
    JAGE_CHECK(p::read_text(p::join(loc_dir, "en_US.json"), us_text) && us_text.find("Howdy") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(loc_dir, "en-US.json")));

    const ed::CommandResult status_r = s.run("loc.status", j::Value(j::Object{}));
    JAGE_CHECK(status_r.ok && j::write(status_r.value).find("Howdy") != std::string::npos);

    const ed::CommandResult rem_r = s.run("loc.remove_language", j::Value(j::Object{{"code", j::Value("en_US")}}));
    JAGE_CHECK(rem_r.ok);
    JAGE_CHECK(!p::exists(p::join(loc_dir, "en_US.json")));
    JAGE_CHECK(!p::exists(p::join(loc_dir, "en-US.json")));

    s.close_project();
    s.shutdown();
}
