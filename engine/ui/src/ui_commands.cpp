// CLI twins of the UI runtime: layout dump and markup validation.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/command_part.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/text/language.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/inject.hpp"
#include "jage/ui/check.hpp"
#include "jage/ui/credits.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/evidence.hpp"
#include "jage/ui/input_glyphs.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/panel_settings.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/sounds.hpp"

namespace jage::ui {
namespace {

// The folder that bounds a markup's references: the project's that holds it, else the markup's own folder.
std::string reference_bound(const std::string& dir) {
    for (std::string at = dir;;) {
        if (platform::exists(platform::join(at, "project.json"))) return at;
        const std::string up(platform::parent_path(at));
        if (up.empty() || up == at) return dir;
        at = up;
    }
}

std::string absolute_of(std::string_view path) {
    const std::string given(path);
    return platform::normalize(platform::is_absolute(given) ? given : platform::join(platform::current_directory(), given));
}

// The folder reference_bound gives for a markup or theme file.
std::string project_bound(std::string_view file) { return reference_bound(std::string(platform::parent_path(absolute_of(file)))); }

// a theme's sheets lie below the assets folder or beside the theme or the markup, never outside the folders that bound those two
bool apply_theme_file(Document& doc, std::string_view theme_path, const platform::ResolvedRoot& markup_root, std::string_view markup_below) {
    if (theme_path.empty()) return true;
    std::string text, error;
    if (!platform::read_text(theme_path, text)) { std::printf("cannot read %s\n", std::string(theme_path).c_str()); return false; }
    UiThemeFile theme;
    if (!read_ui_theme(text, theme, error)) { std::printf("%s: %s\n", std::string(theme_path).c_str(), error.c_str()); return false; }
    if (const std::string sounds_uss = theme_sounds_stylesheet(theme.sounds); !sounds_uss.empty()) {
        (void)doc.add_stylesheet(sounds_uss, std::string(theme_path) + "#sounds");
    }
    const std::string bound = project_bound(theme_path);
    const std::string dir(platform::parent_path(absolute_of(theme_path)));
    const std::string below = dir.size() > bound.size() ? dir.substr(bound.size() + 1) + "/" : std::string();
    const std::string beside_markup = markup_below.empty() ? std::string() : std::string(markup_below) + "/";
    const platform::ResolvedRoot theme_root(bound);
    for (const std::string& sheet : theme.stylesheets) {
        std::string css;
        const auto read = [&](const platform::ResolvedRoot& root, const std::string& path) {
            std::string full, why;
            return root.inside(path, full, why) && platform::read_text(full, css);
        };
        if (!read(markup_root, "assets/" + sheet) && !read(theme_root, "assets/" + sheet) && !read(theme_root, below + sheet) && !read(markup_root, beside_markup + sheet)) {
            std::printf("cannot read theme stylesheet %s\n", sheet.c_str());
            return false;
        }
        (void)doc.add_stylesheet(css, sheet);
    }
    return true;
}

bool load_document(Document& doc, std::string_view markup_path, std::span<const std::string_view> styles, std::string_view theme_path = {}) {
    std::string text;
    if (!platform::read_text(markup_path, text)) { std::printf("cannot read %s\n", std::string(markup_path).c_str()); return false; }
    const std::string dir(platform::parent_path(absolute_of(markup_path)));
    const std::string bound = reference_bound(dir);
    const platform::ResolvedRoot root(bound);
    const std::string below = dir.size() > bound.size() ? dir.substr(bound.size() + 1) : std::string();
    const FileResolver resolver = [&](std::string_view path, std::string& out) {
        std::string full, error;
        if (path.starts_with("asset:")) return root.inside("assets/" + std::string(path.substr(6)), full, error) && platform::read_text(full, out);
        return root.inside(below.empty() ? std::string(path) : below + "/" + std::string(path), full, error) && platform::read_text(full, out);
    };
    if (!apply_theme_file(doc, theme_path, root, below)) return false;
    if (!doc.load_markup(text, markup_path, resolver)) { for (const DocumentIssue& i : doc.issues()) std::printf("  %s:%d: %s\n", i.source.c_str(), i.line, i.message.c_str()); return false; }
    for (const std::string_view s : styles) { std::string css; if (!platform::read_text(s, css)) { std::printf("cannot read %s\n", std::string(s).c_str()); return false; } (void)doc.add_stylesheet(css, s); }
    return true;
}

// --font family=file[:scripts] loads a face
std::shared_ptr<FontSet> load_fonts(std::span<const std::string_view> specs, std::string& error) {
    auto set = std::make_shared<FontSet>();
    for (const std::string_view spec : specs) {
        const std::size_t eq = spec.find('=');
        if (eq == std::string_view::npos) { error = "font spec must be family=file[:script,script]"; return nullptr; }
        const std::string family(spec.substr(0, eq));
        std::string file(spec.substr(eq + 1));
        std::vector<std::string> scripts;
        const std::size_t colon = file.rfind(':');
        if (colon != std::string::npos && colon > 1) { std::string list = file.substr(colon + 1); file.resize(colon); std::size_t st = 0; while (st <= list.size()) { std::size_t c = list.find(',', st); if (c == std::string::npos) c = list.size(); if (c > st) scripts.push_back(list.substr(st, c - st)); st = c + 1; } }
        if (scripts.empty()) scripts = {"latin", "latin-ext"};
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(file, bytes)) { error = "cannot read font " + file; return nullptr; }
        std::vector<std::string_view> views(scripts.begin(), scripts.end());
        if (!load_font_face(*set, family, bytes, views, 32, error)) return nullptr;
    }
    return set;
}

// --safe-insets top,right,bottom,left in layout units: four numbers in the engine's locale-independent syntax
bool parse_insets(std::string_view text, Insets& out) {
    float v[4] = {0, 0, 0, 0};
    std::size_t at = 0;
    for (int i = 0; i < 4; ++i) {
        const std::size_t comma = i < 3 ? text.find(',', at) : text.size();
        if (comma == std::string_view::npos) return false;
        double number = 0;
        if (!core::json::read_number(text.substr(at, comma - at), number) || !std::isfinite(static_cast<float>(number))) return false;
        v[i] = static_cast<float>(number);
        at = comma + 1;
    }
    out = Insets{v[0], v[1], v[2], v[3]};
    return true;
}
// the option's value at args[i + 1]; false (a usage error, exit 2) when it is missing or malformed
bool insets_option(std::span<const std::string_view> args, std::size_t& i, std::string_view sub, Insets& out) {
    const bool present = i + 1 < args.size();
    if (present && parse_insets(args[i + 1], out)) { ++i; return true; }
    core::emit(core::Severity::Error, "ui", "ui " + std::string(sub) + ": --safe-insets: four numbers top,right,bottom,left (got \"" + (present ? std::string(args[i + 1]) : std::string()) + "\")");
    return false;
}

// The files a document's background-image and Image src name for `ui render`: beside the markup, else as given; no project, so no asset store.
class FileImages final : public ImageProvider {
public:
    explicit FileImages(std::string dir) : dir_(std::move(dir)) {}
    bool resolve(std::string_view source, TextureRef& out, ImagePixels* pixels) override {
        const Entry& e = load(source);
        if (e.image.width == 0) return false;
        out = TextureRef{e.key, e.image.width, e.image.height};
        if (pixels != nullptr) { pixels->width = e.image.width; pixels->height = e.image.height; pixels->rgba = e.image.pixels; }
        return true;
    }
    void upload(CanvasRenderer& r) const {
        for (const auto& [source, e] : images_) if (e.image.width != 0) r.register_image(e.key, e.image.width, e.image.height, e.image.pixels);
    }

private:
    struct Entry { std::uint64_t key = 0; assets::Image image; };
    const Entry& load(std::string_view source) {
        const std::string name(source);
        if (const auto it = images_.find(name); it != images_.end()) return it->second;
        Entry& e = images_[name];
        e.key = core::fnv1a64(source) | 1u;
        std::span<const std::uint8_t> logo;
        if (std::uint32_t w = 0, h = 0; engine_logo_png(source, logo, w, h)) {
            if (std::string error; !assets::decode_image_rgba8(logo, e.image, error)) core::emit(core::Severity::Warning, "ui", "ui render: engine logo: " + error);
            return e;
        }
        if (source.starts_with("asset:") || source.starts_with("jage-texture:") || source.starts_with(kSpriteSource)) {
            core::emit(core::Severity::Warning, "ui", "ui render: image " + name + " is drawn from a project's asset store, which ui render does not open; name the file instead");
            return e;
        }
        const std::string beside = platform::join(dir_, name);
        const std::string file = platform::exists(beside) ? beside : platform::exists(name) ? name : std::string();
        if (file.empty()) core::emit(core::Severity::Warning, "ui", "ui render: image " + name + " is neither beside the markup (" + beside + ") nor at that path");
        else if (!assets::load_image_rgba8(file, e.image, "ui")) e.image = assets::Image{};
        return e;
    }
    std::string dir_;
    std::map<std::string, Entry> images_;
};

bool raster_available() { for (const rhi::Backend b : rhi::available_backends()) if (b != rhi::Backend::Null) return true; return false; }

// jage ui check: `file:line:column: error|warning: message` a line, the form code editors read; a file below the current folder is named from there
int cmd_ui_check(std::span<const std::string_view> args) {
    std::vector<std::string_view> paths;
    bool as_json = false;
    for (const std::string_view a : args) {
        if (a == "--json") as_json = true;
        else if (a.starts_with("--")) { std::fprintf(stderr, "ui check has no option %s\n", std::string(a).c_str()); return 2; }
        else paths.push_back(a);
    }
    if (paths.empty()) paths.push_back(".");
    const std::string here = platform::current_directory();
    core::json::Array reports;
    std::size_t files = 0, errors = 0, warnings = 0;
    for (const std::string_view path : paths) {
        UiCheck check;
        std::string error;
        if (!check_ui(path, check, error)) { std::fprintf(stderr, "%s\n", error.c_str()); return 2; }
        files += check.files;
        errors += check.errors();
        warnings += check.findings.size() - check.errors();
        if (as_json) { reports.push_back(ui_check_json(check)); continue; }
        for (const UiFinding& f : check.findings) {
            std::string file = platform::join(check.root, f.file);
            if (file.starts_with(here + "/")) file.erase(0, here.size() + 1);
            std::printf("%s:%d:%d: %s: %s\n", file.c_str(), f.place.line, f.place.column, f.warning ? "warning" : "error", f.message.c_str());
        }
    }
    if (as_json) std::printf("%s", core::json::write(reports.size() == 1 ? reports.front() : core::json::Value(std::move(reports))).c_str());
    else std::printf("%zu files checked, %zu errors, %zu warnings\n", files, errors, warnings);
    return errors == 0 ? 0 : 1;
}

int cmd_ui(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("ui")).c_str(), stdout); return 2; }
    if (const auto part = core::command_part("ui", args)) return part(args);
    const std::string_view sub = args[0];
    if (sub == "check") return cmd_ui_check(args.subspan(1));
    if (sub == "render" && args.size() > 1) {
        std::vector<std::string_view> styles, fonts;
        std::string out;
        std::uint32_t w = 800, h = 600;
        Insets insets;
        bool default_fonts = false;
        for (std::size_t i = 2; i < args.size(); ++i) {
            if (args[i] == "--default-fonts") default_fonts = true;
            else if (args[i] == "--style" && i + 1 < args.size()) styles.push_back(args[++i]);
            else if (args[i] == "--font" && i + 1 < args.size()) fonts.push_back(args[++i]);
            else if (args[i] == "--out" && i + 1 < args.size()) out = std::string(args[++i]);
            else if (args[i] == "--safe-insets") { if (!insets_option(args, i, sub, insets)) return 2; }
            else if (args[i] == "--size" && i + 1 < args.size()) { const std::string s(args[++i]); const std::size_t x = s.find('x'); if (x != std::string::npos) { w = static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10)); h = static_cast<std::uint32_t>(std::strtoul(s.c_str() + x + 1, nullptr, 10)); } }
        }
        if (out.empty()) { std::printf("render needs --out <file.png>\n"); return 2; }
        if (!raster_available()) { std::printf("no native backend on this machine\n"); return 1; }
        std::string error;
        std::shared_ptr<FontSet> set = load_fonts(fonts, error);
        if (!set) { std::printf("%s\n", error.c_str()); return 1; }
        if (default_fonts) {
            std::vector<std::string> missing;
            if (!load_default_fonts(*set, error, {}, &missing)) { std::printf("%s\n", error.c_str()); return 1; }
            if (!missing.empty()) { std::printf("%s\n", missing_default_fonts_text({}, missing).c_str()); return 1; }
            (void)add_system_font(*set, project_system_font_options(project_bound(args[1])));
        }
        Document doc;
        if (!load_document(doc, args[1], styles)) return 1;
        doc.set_safe_insets(insets);
        rhi::DeviceDesc dd;
        dd.name = "jage-ui-render";
        std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
        if (!dev) { std::printf("cannot create a device\n"); return 1; }
        Painter painter(set);
        auto images = std::make_shared<FileImages>(std::string(platform::parent_path(args[1])));
        painter.set_image_provider(images);
        std::vector<std::uint8_t> pixels;
        if (!render_document_to_image(*dev, doc, painter, w, h, pixels, error, Color::rgba(0.17f, 0.17f, 0.17f, 1), [&](CanvasRenderer& r) { images->upload(r); })) { std::printf("%s\n", error.c_str()); return 1; }
        assets::Image img;
        img.width = w; img.height = h; img.pixels = std::move(pixels);
        if (!platform::write_file(out, assets::encode_png(img))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
        for (const DocumentIssue& i : doc.issues()) std::printf("  issue %s:%d: %s\n", i.source.c_str(), i.line, i.message.c_str());
        std::printf("rendered %ux%u to %s (%s)\n", w, h, out.c_str(), std::string(rhi::backend_name(dev->capabilities().backend)).c_str());
        return 0;
    }
    if (sub == "profile" && args.size() > 1) {
        // Runs the document through full restyle, layout, paint and uncached text layout for N frames and prints the zones the profiler recorded.
        std::vector<std::string_view> styles, fonts;
        float w = 800, h = 600;
        int frames = 100;
        bool default_fonts = false;
        for (std::size_t i = 2; i < args.size(); ++i) {
            if (args[i] == "--default-fonts") default_fonts = true;
            else if (args[i] == "--style" && i + 1 < args.size()) styles.push_back(args[++i]);
            else if (args[i] == "--font" && i + 1 < args.size()) fonts.push_back(args[++i]);
            else if (args[i] == "--frames" && i + 1 < args.size()) frames = std::max(1, std::atoi(std::string(args[++i]).c_str()));
            else if (args[i] == "--size" && i + 1 < args.size()) { const std::string s(args[++i]); const std::size_t x = s.find('x'); if (x != std::string::npos) { w = std::strtof(s.c_str(), nullptr); h = std::strtof(s.c_str() + x + 1, nullptr); } }
        }
        std::string error;
        std::shared_ptr<FontSet> set = load_fonts(fonts, error);
        if (!set) { std::printf("%s\n", error.c_str()); return 1; }
        if (default_fonts) {
            std::vector<std::string> missing;
            if (!load_default_fonts(*set, error, {}, &missing)) { std::printf("%s\n", error.c_str()); return 1; }
            if (!missing.empty()) { std::printf("%s\n", missing_default_fonts_text({}, missing).c_str()); return 1; }
            (void)add_system_font(*set, project_system_font_options(project_bound(args[1])));
        }
        Document doc;
        if (!load_document(doc, args[1], styles)) return 1;
        Painter painter(set);
        doc.set_measure(painter.measure());
        doc.set_size(w, h);
        DrawList list;
        (void)doc.update();
        painter.paint(doc, list);  // the first frame rasterises the glyphs and fills the text caches
        std::size_t elements = 0, labels = 0, characters = 0;
        std::vector<const Element*> texts;
        doc.root().visit([&](Element&) { ++elements; });
        texts = profiled_texts(doc.root());
        for (const Element* e : texts) { ++labels; characters += e->display_text().size(); }
        struct Total { std::uint64_t calls = 0; std::int64_t nanoseconds = 0; };
        std::map<std::string, Total> totals;
        for (int f = 0; f < frames; ++f) {
            core::reset();
            doc.restyle_all();
            doc.root().mark_layout_dirty();
            (void)doc.update();
            painter.paint(doc, list);
            for (const Element* e : texts) (void)layout_text(e->display_text(), painter.text_style_of(*e, text_wrap_width(*e)), *set);
            const core::Capture capture = core::capture();
            for (const core::Zone& z : capture.zones) { Total& t = totals[std::string(z.name)]; ++t.calls; t.nanoseconds += z.end - z.start; }
        }
        std::printf("%s: %d frames, %zu elements, %zu texts, %zu bytes of text, %zu glyphs rasterised, %zu draw batches\n", std::string(args[1]).c_str(), frames, elements, labels, characters, [&] { std::size_t n = 0; for (std::size_t i = 0; i < set->count(); ++i) n += set->face(i).glyphs_rasterised(); return n; }(), list.draw_count());
        std::printf("  %-14s %12s %14s %14s\n", "zone", "calls/frame", "us/frame", "us/call");
        for (const auto& [name, t] : totals) std::printf("  %-14s %12.1f %14.1f %14.2f\n", name.c_str(), static_cast<double>(t.calls) / frames, static_cast<double>(t.nanoseconds) / 1000.0 / frames, static_cast<double>(t.nanoseconds) / 1000.0 / static_cast<double>(t.calls));
        const StyleStats style = doc.last_style();
        std::printf("  cascade per frame: %llu elements styled, %llu selectors tried, %llu rules matched, %llu declarations applied (%llu name lookups, %llu var() resolutions, %llu style copies)\n",
                    static_cast<unsigned long long>(style.elements), static_cast<unsigned long long>(style.selectors),
                    static_cast<unsigned long long>(style.rules), static_cast<unsigned long long>(style.declarations),
                    static_cast<unsigned long long>(style.name_lookups), static_cast<unsigned long long>(style.var_resolutions),
                    static_cast<unsigned long long>(style.style_copies));
        const GlyphPageBudget budget = glyph_page_budget();
        const GlyphStats gstats = set->stats();
        std::printf("  glyph pages: %zu bytes in set (%zu bytes process, budget %zu face / %zu process, %llu refused)",
                    set->page_bytes(), glyph_pages_adopted_bytes(), budget.face, budget.process,
                    static_cast<unsigned long long>(gstats.glyphs_refused_budget));
        bool first_face = true;
        for (std::size_t i = 0; i < set->count(); ++i) {
            const std::size_t b = set->face(i).page_bytes();
            if (b == 0) continue;
            std::printf("%s%s=%zu", first_face ? " [" : ", ", set->face(i).family.c_str(), b);
            first_face = false;
        }
        std::printf("%s\n", first_face ? "" : "]");
        return 0;
    }
    if (sub == "reference") {
        bool write = false;
        std::string dir;
        if (!platform::get_env("JAGE_UI_REFERENCE_DIR", dir)) {
            const std::string exe = platform::executable_directory();
            for (const char* rel : {"../../engine/ui/tests/ref", "../../../engine/ui/tests/ref"}) { const std::string n = platform::normalize(platform::join(exe, rel)); if (platform::is_directory(platform::join(n, "../fixtures"))) { dir = n; break; } }
            if (dir.empty()) dir = platform::normalize(platform::join(exe, "../../engine/ui/tests/ref"));
        }
        for (std::size_t i = 1; i < args.size(); ++i) { if (args[i] == "--write") write = true; else if (args[i] == "--dir" && i + 1 < args.size()) dir = std::string(args[++i]); }
        if (!raster_available()) { std::printf("skip: no native backend\n"); return 0; }
        const std::string fixtures = platform::join(platform::join(dir, ".."), "fixtures");
        const std::string library(engine_font_directory());
        const std::string specs[] = {"Roboto=" + platform::join(library, kChromeLatinFont) + ":latin,latin-ext,greek,cyrillic", "NotoNaskhArabic=" + platform::join(library, kChromeArabicFont) + ":arabic", "NotoSansHebrew=" + platform::join(fixtures, "fonts/NotoSansHebrew.ttf") + ":hebrew"};
        const std::string_view spec_views[] = {specs[0], specs[1], specs[2]};
        std::string error;
        std::shared_ptr<FontSet> set = load_fonts(spec_views, error);
        if (!set) { std::printf("%s\n", error.c_str()); return 1; }
        rhi::DeviceDesc dd;
        dd.name = "jage-ui-reference";
        std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
        if (!dev) { std::printf("cannot create a device\n"); return 1; }
        std::string defaults_error;
        std::vector<std::string> missing;
        bool defaults = load_default_fonts(*set, defaults_error, {}, &missing);
        if (defaults && !missing.empty()) { defaults = false; defaults_error = missing_default_fonts_text({}, missing); }
        Painter painter(set);
        int failed = 0;
        struct Doc { const char* name; std::uint32_t width, height; };
        const rhi::Backend backend = dev->capabilities().backend;
        for (const Doc& d : {Doc{"controls", 320, 240}, Doc{"layout", 320, 240}, Doc{"text", 320, 240}, Doc{"cjk", 400, 300}, Doc{"number-pad", 320, 480}, Doc{"layout-depth", 512, 384}}) {
            const std::string name = d.name;
            if (name == "cjk" && !defaults) { std::printf("  FAIL cjk: %s\n", defaults_error.c_str()); ++failed; continue; }
            Document doc;
            std::string markup;
            if (!platform::read_text(platform::join(fixtures, name + ".uxml"), markup)) { std::printf("  FAIL %s: fixture missing\n", name.c_str()); ++failed; continue; }
            if (!doc.load_markup(markup, name, [&](std::string_view path, std::string& text) { return platform::read_text(platform::join(fixtures, std::string(path)), text); })) { std::printf("  FAIL %s: markup\n", name.c_str()); ++failed; continue; }
            if (name == "number-pad") { doc.set_size(static_cast<float>(d.width), static_cast<float>(d.height)); doc.set_measure(painter.measure()); doc.update(); doc.focus(doc.find("marker-width")); doc.update(); }
            std::vector<std::uint8_t> pixels;
            if (!render_document_to_image(*dev, doc, painter, d.width, d.height, pixels, error)) { std::printf("  FAIL %s: %s\n", name.c_str(), error.c_str()); ++failed; continue; }
            // a backend other than Metal keeps its own reference (name.d3d12.rgba, name.vulkan.rgba) where its output differs from the shared one
            const std::string_view suffix = rhi::reference_suffix(backend);
            const std::string shared = platform::join(dir, name + ".rgba"), own = platform::join(dir, name + std::string(suffix) + ".rgba");
            const std::string file = !suffix.empty() && (write || platform::exists(own)) ? own : shared;
            if (write) { (void)platform::create_directories(dir); if (!platform::write_file(file, pixels)) { std::printf("  FAIL %s: cannot write\n", name.c_str()); ++failed; } else { assets::Image img; img.width = d.width; img.height = d.height; img.pixels = pixels; (void)platform::write_file(file.substr(0, file.size() - 5) + ".png", assets::encode_png(img)); std::printf("  wrote %s\n", file.c_str()); } continue; }
            std::vector<std::uint8_t> ref;
            if (!platform::read_file(file, ref)) { std::printf("  FAIL %s: no reference (run jage ui reference --write)\n", name.c_str()); ++failed; continue; }
            const std::size_t diff = rhi::compare_reference(pixels, ref, 2);
            if (diff == 0) std::printf("  ok   %s\n", name.c_str()); else { std::printf("  FAIL %s: %zu bytes differ\n", name.c_str(), diff); ++failed; }
        }
        return failed == 0 ? 0 : 1;
    }
    if (sub == "evidence" && args.size() > 1) {
        EvidenceExportOptions opt;
        std::string markup;
        std::string project;
        bool json_out = false;
        std::size_t start = 1;
        if (args[1] != "--project" && !args[1].starts_with("--")) {
            markup = std::string(args[1]);
            start = 2;
        }
        auto split_list = [](std::string_view sv, std::vector<std::string>& dst) {
            dst.clear();
            std::size_t at = 0;
            while (at <= sv.size()) {
                std::size_t c = sv.find(',', at);
                if (c == std::string_view::npos) c = sv.size();
                if (c > at) dst.emplace_back(sv.substr(at, c - at));
                at = c + 1;
            }
        };
        for (std::size_t i = start; i < args.size(); ++i) {
            if (args[i] == "--default-fonts") opt.default_fonts = true;
            else if (args[i] == "--no-captures") opt.write_captures = false;
            else if (args[i] == "--json") json_out = true;
            else if (args[i] == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
            else if (args[i] == "--out" && i + 1 < args.size()) opt.out_dir = std::string(args[++i]);
            else if (args[i] == "--style" && i + 1 < args.size()) opt.extra_styles.emplace_back(args[++i]);
            else if (args[i] == "--font" && i + 1 < args.size()) opt.font_specs.emplace_back(args[++i]);
            else if (args[i] == "--product" && i + 1 < args.size()) opt.product = std::string(args[++i]);
            else if (args[i] == "--screen-id" && i + 1 < args.size()) opt.screen_id = std::string(args[++i]);
            else if (args[i] == "--screen-kind" && i + 1 < args.size()) opt.screen_kind = std::string(args[++i]);
            else if (args[i] == "--cancel" && i + 1 < args.size()) opt.cancel_action = std::string(args[++i]);
            else if (args[i] == "--cancel-reason" && i + 1 < args.size()) opt.cancel_reason = std::string(args[++i]);
            else if (args[i] == "--locale" && i + 1 < args.size()) opt.default_locale = std::string(args[++i]);
            else if (args[i] == "--longest-locale" && i + 1 < args.size()) opt.longest_locale = std::string(args[++i]);
            else if (args[i] == "--targets" && i + 1 < args.size()) split_list(args[++i], opt.targets);
            else if (args[i] == "--scene-samples" && i + 1 < args.size()) split_list(args[++i], opt.scene_samples);
            else if (args[i] == "--options" && i + 1 < args.size()) split_list(args[++i], opt.options);
            else if (args[i] == "--size" && i + 1 < args.size()) {
                EvidenceResolution r;
                if (!parse_resolution(args[++i], r)) { std::printf("invalid --size\n"); return 2; }
                opt.reference_resolution.width = r.width;
                opt.reference_resolution.height = r.height;
            } else if (args[i] == "--resolutions" && i + 1 < args.size()) {
                std::vector<std::string> parts;
                split_list(args[++i], parts);
                opt.resolutions.clear();
                for (const std::string& p : parts) {
                    EvidenceResolution r;
                    if (!parse_resolution(p, r)) { std::printf("invalid resolution %s\n", p.c_str()); return 2; }
                    opt.resolutions.push_back(r);
                }
            } else {
                std::printf("unknown or incomplete option %s\n", std::string(args[i]).c_str());
                return 2;
            }
        }
        if (opt.out_dir.empty() || (markup.empty() == project.empty())) {
            std::printf("evidence needs <markup> or --project <dir>, plus --out <dir>\n");
            return 2;
        }
        opt.generator_command = !project.empty() ? "jage ui evidence --project" : "jage ui evidence";
        EvidenceManifest manifest;
        EvidenceExportSummary summary;
        std::string error;
        const bool ok = !project.empty()
                            ? export_project_evidence(project, opt, manifest, summary, error)
                            : export_document_evidence(markup, opt, manifest, summary, error);
        if (!ok) {
            std::printf("%s\n", error.c_str());
            return 1;
        }
        if (json_out) {
            std::printf("%s", core::json::write(evidence_summary_to_json(summary)).c_str());
        } else {
            std::printf("wrote %s (%zu screens, %zu nodes, %zu edges, %zu text, %zu contrast, %zu captures, %s)\n",
                        summary.manifest_path.c_str(), summary.screens, summary.nodes, summary.edges,
                        summary.text, summary.contrast, summary.screenshots, summary.capture_backend.c_str());
        }
        return 0;
    }
    if (sub == "types") { for (const ElementTypeInfo& t : element_types()) std::printf("%-14s focusable=%d leaf=%d\n", std::string(t.type).c_str(), t.focusable ? 1 : 0, t.leaf ? 1 : 0); return 0; }
    if ((sub == "layout" || sub == "validate" || sub == "sounds") && args.size() > 1) {
        std::vector<std::string_view> styles;
        std::string_view theme_path;
        bool as_json = false;
        float w = 800, h = 600;
        Insets insets;
        for (std::size_t i = 2; i < args.size(); ++i) {
            if (args[i] == "--style" && i + 1 < args.size()) styles.push_back(args[++i]);
            else if (args[i] == "--theme" && i + 1 < args.size()) theme_path = args[++i];
            else if (args[i] == "--json") as_json = true;
            else if (args[i] == "--safe-insets") { if (!insets_option(args, i, sub, insets)) return 2; }
            else if (args[i] == "--size" && i + 1 < args.size()) { const std::string s(args[++i]); const std::size_t x = s.find('x'); if (x != std::string::npos) { w = std::strtof(s.c_str(), nullptr); h = std::strtof(s.c_str() + x + 1, nullptr); } }
        }
        Document doc;
        if (!load_document(doc, args[1], styles, theme_path)) return 1;
        doc.set_size(w, h);
        doc.set_safe_insets(insets);
        (void)doc.update();
        if (sub == "sounds") {
            const std::string_view root_bus = doc.sound_bus_for(doc.root());
            const std::string_view rf = doc.sound_for(doc.root(), UiSoundEvent::Focus);
            const std::string_view rp = doc.sound_for(doc.root(), UiSoundEvent::Press);
            const std::string_view rc = doc.sound_for(doc.root(), UiSoundEvent::Confirm);
            const std::string_view rx = doc.sound_for(doc.root(), UiSoundEvent::Cancel);
            const auto show = [](std::string_view v) noexcept -> std::string_view { return v.empty() ? std::string_view("none") : v; };
            if (as_json) {
                core::json::Object root_obj;
                root_obj.emplace_back("bus", core::json::Value(std::string(root_bus)));
                root_obj.emplace_back("focus", core::json::Value(std::string(rf)));
                root_obj.emplace_back("press", core::json::Value(std::string(rp)));
                root_obj.emplace_back("confirm", core::json::Value(std::string(rc)));
                root_obj.emplace_back("cancel", core::json::Value(std::string(rx)));
                core::json::Array overrides;
                doc.root().visit([&](const Element& el) {
                    if (&el == &doc.root()) return;
                    const std::string_view ebus = doc.sound_bus_for(el);
                    const std::string_view ef = doc.sound_for(el, UiSoundEvent::Focus);
                    const std::string_view ep = doc.sound_for(el, UiSoundEvent::Press);
                    const std::string_view ec = doc.sound_for(el, UiSoundEvent::Confirm);
                    const std::string_view ex = doc.sound_for(el, UiSoundEvent::Cancel);
                    if (ef == rf && ep == rp && ec == rc && ex == rx && ebus == root_bus) return;
                    core::json::Object item;
                    item.emplace_back("type", core::json::Value(el.type()));
                    item.emplace_back("name", core::json::Value(el.name()));
                    item.emplace_back("bus", core::json::Value(std::string(ebus)));
                    item.emplace_back("focus", core::json::Value(std::string(ef)));
                    item.emplace_back("press", core::json::Value(std::string(ep)));
                    item.emplace_back("confirm", core::json::Value(std::string(ec)));
                    item.emplace_back("cancel", core::json::Value(std::string(ex)));
                    overrides.emplace_back(std::move(item));
                });
                root_obj.emplace_back("overrides", core::json::Value(std::move(overrides)));
                root_obj.emplace_back("issues", core::json::Value(static_cast<std::int64_t>(doc.issues().size())));
                std::printf("%s\n", core::json::write_line(core::json::Value(std::move(root_obj))).c_str());
            } else {
                for (const DocumentIssue& i : doc.issues()) std::printf("  issue %s:%d: %s\n", i.source.c_str(), i.line, i.message.c_str());
                const std::string_view sf = show(rf), sp = show(rp), sc = show(rc), sx = show(rx);
                std::printf("bus=%.*s focus=%.*s press=%.*s confirm=%.*s cancel=%.*s\n",
                            static_cast<int>(root_bus.size()), root_bus.data(),
                            static_cast<int>(sf.size()), sf.data(),
                            static_cast<int>(sp.size()), sp.data(),
                            static_cast<int>(sc.size()), sc.data(),
                            static_cast<int>(sx.size()), sx.data());
                doc.root().visit([&](const Element& el) {
                    if (&el == &doc.root()) return;
                    const std::string_view ebus = doc.sound_bus_for(el);
                    const std::string_view ef = doc.sound_for(el, UiSoundEvent::Focus);
                    const std::string_view ep = doc.sound_for(el, UiSoundEvent::Press);
                    const std::string_view ec = doc.sound_for(el, UiSoundEvent::Confirm);
                    const std::string_view ex = doc.sound_for(el, UiSoundEvent::Cancel);
                    if (ef == rf && ep == rp && ec == rc && ex == rx && ebus == root_bus) return;
                    const std::string_view of = show(ef), op = show(ep), oc = show(ec), ox = show(ex);
                    std::printf("  %.*s#%.*s bus=%.*s focus=%.*s press=%.*s confirm=%.*s cancel=%.*s\n",
                                static_cast<int>(el.type().size()), el.type().data(),
                                static_cast<int>(el.name().size()), el.name().data(),
                                static_cast<int>(ebus.size()), ebus.data(),
                                static_cast<int>(of.size()), of.data(),
                                static_cast<int>(op.size()), op.data(),
                                static_cast<int>(oc.size()), oc.data(),
                                static_cast<int>(ox.size()), ox.data());
                });
            }
            return doc.issues().empty() ? 0 : 1;
        }
        for (const DocumentIssue& i : doc.issues()) std::printf("  issue %s:%d: %s\n", i.source.c_str(), i.line, i.message.c_str());
        if (sub == "layout") {
            std::printf("%s", doc.dump().c_str());
        } else {
            std::size_t elements = 0;
            doc.root().visit([&](Element&) { ++elements; });
            std::printf("%zu elements, %zu issues\n", elements, doc.issues().size());
        }
        return doc.issues().empty() ? 0 : 1;
    }
    std::printf("unknown ui subcommand\n");
    return 2;
}

bool probe_ui_document() {
    Document doc;
    if (!doc.load_markup("<UI><VisualElement name=\"root\" style=\"flex-direction: row; width: 200px; height: 100px\"><Button name=\"b\" text=\"Probe\" style=\"flex-grow: 1\"/><Label name=\"l\" text=\"x\"/></VisualElement></UI>")) return false;
    doc.set_size(300, 300);
    if (!doc.update()) return false;
    const Element* b = doc.find("b");
    Document login;  // a password field: the dump and the markup carry no character of its text
    if (!login.load_markup("<UI><TextField name=\"pw\" password=\"true\" text=\"probe-secret\"/></UI>")) return false;
    login.set_size(300, 100);
    if (!login.update()) return false;
    const bool masked = login.dump().find("probe-secret") == std::string::npos && serialize_markup(login.root()).find("probe-secret") == std::string::npos;
    Document depth;
    const bool depth_ok = depth.add_stylesheet(
        ".g { display: grid; grid-template-columns: repeat(2, 1fr); gap: 10px; width: 210px; }"
        ".r { aspect-ratio: 16 / 9; background-image: linear-gradient(90deg, #ff0000, #0000ff); box-shadow: 0 4px 8px rgba(0, 0, 0, 0.5); z-index: 2; }"
        ".b { z-index: 1; }", "probe.uss") &&
        depth.load_markup(R"(<UI><VisualElement class="g"><VisualElement name="a" class="r"/><VisualElement name="b" class="b"/></VisualElement></UI>)");
    depth.set_size(240, 160);
    const bool depth_laid = depth_ok && depth.update() && depth.issues().empty();
    const Element* a = depth.find("a");
    const bool depth_geom = depth_laid && a != nullptr && std::fabs(a->box().world.width - 100.0f) < 0.5f && std::fabs(a->box().world.height - 56.25f) < 0.5f;
    return b != nullptr && b->box().world.width > 100 && doc.issues().empty() && masked && depth_geom;
}

bool probe_ui_input_glyphs() {
    auto fonts = std::make_shared<FontSet>();
    DrawList dl;
    const GlyphSet& letters = builtin_glyph_set("letters");
    for (std::uint16_t i = static_cast<std::uint16_t>(GlyphId::PadSouth); i <= static_cast<std::uint16_t>(GlyphId::PadRightStickRight); ++i) {
        const std::size_t before = dl.vertices().size();
        draw_glyph(dl, *fonts, letters, static_cast<GlyphId>(i), Rect{0, 0, 32, 32}, GlyphStyle{});
        if (dl.vertices().size() <= before) return false;
    }
    platform::pin_device_class(platform::DeviceClass::None);
    platform::reset_injected_input();
    std::vector<platform::Event> evs;
    (void)platform::poll_events(evs);
    Document doc;
    if (!doc.load_markup("<UI><InputPrompt name=\"p\" glyph-keyboard=\"key/e\" glyph-gamepad=\"pad/south\" text=\"Interact\"/></UI>")) return false;
    Painter painter(fonts);
    doc.set_measure(painter.measure());
    doc.set_size(400, 100);
    (void)doc.update();
    DrawList kb_dl;
    painter.paint(doc, kb_dl);
    const std::uint32_t pad = platform::add_virtual_gamepad(platform::DeviceClass::GamepadLetters);
    if (pad == platform::kNoGamepad) return false;
    platform::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(platform::GamepadButton::A)] = true;
    (void)platform::inject_gamepad_state(pad, gs);
    (void)platform::poll_events(evs);
    const bool updated = doc.update();
    DrawList pad_dl;
    painter.paint(doc, pad_dl);
    platform::reset_injected_input();
    (void)platform::poll_events(evs);
    return updated && !kb_dl.vertices().empty() && !pad_dl.vertices().empty() &&
           (kb_dl.vertices().size() != pad_dl.vertices().size() ||
            std::memcmp(kb_dl.vertices().data(), pad_dl.vertices().data(), kb_dl.vertices().size() * sizeof(CanvasVertex)) != 0);
}

bool probe_ui_evidence() {
    Document doc;
    if (!doc.load_markup("<UI><VisualElement style=\"background-color: #20232b; padding: 12px;\">"
                         "<Label name=\"title\" text=\"Menu\" style=\"color: #faf9f5; font-size: 28px;\"/>"
                         "<Button name=\"play\" text=\"Play\" style=\"background-color: #24587b; color: #faf9f5; font-size: 18px; min-height: 44px;\"/>"
                         "<Button name=\"quit\" text=\"Quit\" style=\"background-color: #343945; color: #faf9f5; font-size: 18px; min-height: 44px;\"/>"
                         "</VisualElement></UI>")) {
        return false;
    }
    doc.set_size(1280.0f, 720.0f);
    (void)doc.update(0.0f);
    FontSet fonts;
    ScreenExtractOptions opt;
    opt.screen_id = "probe";
    opt.screen_kind = "menu";
    opt.initial_focus = "play";
    opt.cancel.action = "close";
    opt.capture_resolution = EvidenceResolution{1280, 720};
    EvidenceScreen s1, s2;
    std::vector<EvidenceText> t1, t2;
    std::vector<EvidenceContrast> c1, c2;
    extract_screen_evidence(doc, fonts, opt, s1, t1, c1);
    extract_screen_evidence(doc, fonts, opt, s2, t2, c2);
    EvidenceManifest m1, m2;
    m1.product = m2.product = "probe";
    m1.targets = m2.targets = {"pc"};
    m1.screens.push_back(s1);
    m2.screens.push_back(s2);
    m1.text = t1;
    m2.text = t2;
    m1.contrast = c1;
    m2.contrast = c2;
    return s1.nodes.size() == 2 && s1.edges.size() >= 2 && !t1.empty() && c1.size() >= 3 &&
           serialize_evidence_json(m1) == serialize_evidence_json(m2);
}

bool probe_ui_theme_sounds() {
    Document doc;
    if (!doc.add_stylesheet(":root { sound-focus: ui/focus; sound-press: ui/press; sound-confirm: ui/confirm; sound-cancel: ui/cancel; }", "probe-theme")) return false;
    if (!doc.load_markup("<UI><Button name=\"ok\" text=\"Ok\" style=\"width: 120px; height: 40px\"/></UI>")) return false;
    doc.set_size(200, 100);
    if (!doc.update()) return false;
    std::vector<UiSoundEvent> seen;
    std::vector<std::string> clips;
    doc.on_sound = [&](const Element&, UiSoundEvent ev, std::string_view clip, std::string_view bus) {
        if (bus == kDefaultUiSoundBus) { seen.push_back(ev); clips.emplace_back(clip); }
    };
    Element* ok = doc.find("ok");
    if (ok == nullptr) return false;
    doc.root().on_navigation = [](Element&, NavigationEvent& e) { if (e.kind == NavigationEvent::Kind::Cancel) e.stopped = true; };
    doc.set_focus_visible(true);
    doc.focus(ok);
    const Rect r = ok->box().world;
    PointerEvent p; p.x = r.x + r.width * 0.5f; p.y = r.y + r.height * 0.5f; p.button = PointerButton::Left;
    doc.pointer_down(p);
    doc.pointer_up(p);
    (void)doc.cancel(*ok);
    return seen.size() == 4 && seen[0] == UiSoundEvent::Focus && seen[1] == UiSoundEvent::Press && seen[2] == UiSoundEvent::Confirm && seen[3] == UiSoundEvent::Cancel &&
           clips[0] == "ui/focus" && clips[1] == "ui/press" && clips[2] == "ui/confirm" && clips[3] == "ui/cancel";
}

}  // namespace
}  // namespace jage::ui

JAGE_COMMAND("ui", "ui", "check, lay out, validate, render, export evidence and inspect UI markup documents", "check [<project, folder or file>]... [--json] (every mistake in markup and stylesheets as file:line:column, the one you want while you write a screen) | layout <markup> [--style <uss>]... [--theme <theme.json>] [--size WxH] [--safe-insets top,right,bottom,left] | validate <markup> [--style <uss>]... [--theme <theme.json>] (whether one screen opens with the stylesheets and the theme named here, as the game puts them together; use check for the rest) | sounds <markup> [--style <uss>]... [--theme <theme.json>] [--json] | render <markup> --out <png> [--style <uss>]... [--size WxH] [--safe-insets top,right,bottom,left] "
             "[--font family=file[:scripts]]... [--default-fonts] | evidence <markup> --out <dir> [--project <dir>] [--style <uss>]... [--size WxH] [--resolutions <list>] [--targets <list>] [--locale <code>] [--longest-locale <code>] [--product <name>] [--screen-id <id>] [--screen-kind <kind>] [--cancel <action>] [--cancel-reason <text>] [--scene-samples <list>] [--options <list>] [--font family=file[:scripts]]... [--default-fonts] [--no-captures] [--json] | profile <markup> [--style <uss>]... [--size WxH] [--font family=file[:scripts]]... "
             "[--default-fonts] [--frames N] | reference [--write] [--dir <ref dir>] | types", &jage::ui::cmd_ui, None,
             {.values = "size safe-insets resolutions targets locale longest-locale product screen-id screen-kind cancel cancel-reason scene-samples options frames",
              .paths = "style theme out font project dir",
              .flags = "json default-fonts no-captures write"});
JAGE_TEST_SCENE_PROBE("document", "ui", &jage::ui::probe_ui_document);
JAGE_TEST_SCENE_PROBE("input_glyphs", "ui", &jage::ui::probe_ui_input_glyphs);
JAGE_TEST_SCENE_PROBE("evidence", "ui", &jage::ui::probe_ui_evidence);
JAGE_TEST_SCENE_PROBE("theme_sounds", "ui", &jage::ui::probe_ui_theme_sounds);

// ---- jage loc: the terms tooling on the command line ---------------------------------------
#include "jage/ui/loc_tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/ui/localized_assets.hpp"

namespace jage::ui {
namespace {

// jage loc voice <folder> report|scan|bind|speaker|track: the lines and the clips that speak them
int cmd_loc_voice(text::LocalizationSource& src, std::span<const std::string_view> args) {
    const std::string_view op = args.size() > 2 ? args[2] : std::string_view();
    std::string project, language, pattern(kVoicePattern), error;
    bool json = false, accept = false;
    std::vector<std::string_view> rest;
    for (std::size_t i = 3; i < args.size(); ++i) {
        if (args[i] == "--project" && i + 1 < args.size()) project = std::string(args[++i]);
        else if (args[i] == "--language" && i + 1 < args.size()) language = std::string(args[++i]);
        else if (args[i] == "--pattern" && i + 1 < args.size()) pattern = std::string(args[++i]);
        else if (args[i] == "--json") json = true;
        else if (args[i] == "--accept") accept = true;
        else rest.push_back(args[i]);
    }
    // the folder of the tables lies in the project: the nearest one above with an assets/
    if (project.empty()) {
        std::string at = platform::absolute_path(args[1]);
        while (!at.empty() && !platform::is_directory(platform::join(at, "assets"))) {
            const std::string up(platform::parent_path(at));
            if (up == at) { at.clear(); break; }
            at = up;
        }
        if (at.empty()) { std::printf("no project with an assets folder above %s: name it with --project\n", std::string(args[1]).c_str()); return 1; }
        project = at;
    }
    if (op == "report") {
        if (!language.empty() && src.language(language) == nullptr) { std::printf("no language %s\n", language.c_str()); return 1; }
        VoiceReport r;
        if (!voice_report(src, project, r, error, language, pattern)) { std::printf("%s\n", error.c_str()); return 1; }
        if (json) { std::printf("%s\n", core::json::write(voice_report_json(r)).c_str()); return 0; }
        for (const VoiceIssue& i : r.issues) std::printf("  %-8s %s%s%s%s%s\n", i.kind.c_str(), i.term.c_str(), i.language.empty() ? "" : " [", i.language.c_str(), i.language.empty() ? "" : "] ", i.clip.c_str());
        for (const VoiceCoverage& c : r.languages) std::printf("%s: %zu of %zu lines have a clip, %zu without a file, %zu outdated\n", c.language.c_str(), c.bound, c.lines, c.no_file, c.outdated);
        return 0;
    }
    if (op == "scan") {
        VoiceScan scan;
        if (!scan_voices(src, project, pattern, accept, scan, error) || !src.save(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (const VoiceScan::Binding& b : scan.bound) std::printf("  %s [%s] %s\n", b.term.c_str(), b.language.c_str(), b.clip.c_str());
        std::printf("%zu bound, %zu kept\n", scan.bound.size(), scan.kept);
        return 0;
    }
    if (op == "bind" && rest.size() >= 2) {
        if (!bind_voice(src, project, rest[0], rest[1], rest.size() > 2 ? rest[2] : std::string_view(), error) || !src.save(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("%s %s [%s]\n", rest.size() > 2 ? "bound" : "unbound", std::string(rest[0]).c_str(), std::string(rest[1]).c_str());
        return 0;
    }
    if (op == "speaker" && !rest.empty()) {
        if (src.term(rest[0]) == nullptr) { std::printf("no term %s\n", std::string(rest[0]).c_str()); return 1; }
        text::TermDefinition& d = src.define(rest[0]);
        d.speaker = rest.size() > 1 ? std::string(rest[1]) : std::string();
        d.voiced = d.voiced || !d.speaker.empty();
        if (!src.save(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("%s: %s\n", d.key.c_str(), d.speaker.empty() ? "no speaker" : d.speaker.c_str());
        return 0;
    }
    if (op == "track" && rest.size() >= 2) {
        const text::LanguageTable* t = src.table(rest[1]);
        const text::TermEntry* e = t != nullptr ? t->find(rest[0]) : nullptr;
        if (e == nullptr || e->voice.clip.empty()) { std::printf("%s has no clip in %s\n", std::string(rest[0]).c_str(), std::string(rest[1]).c_str()); return 1; }
        assets::SpeechTrack track;
        if (!voice_track(*e, rest[1], project, track, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (json) { std::printf("%s\n", core::json::write(assets::speech_track_json(track)).c_str()); return 0; }
        for (const assets::SubtitleCue& c : track.cues) std::printf("  %7.2f %7.2f  %s\n", c.start_ms * 0.001, c.end_ms * 0.001, c.text.c_str());
        for (const assets::VisemeKey& k : track.visemes) std::printf("  %7.2f %s %.2f\n", k.at_ms * 0.001, std::string(assets::viseme_name(k.shape)).c_str(), static_cast<double>(k.weight) / 255);
        std::printf("%.2f s, %zu cues, %zu mouth shapes\n", track.duration_ms * 0.001, track.cues.size(), track.visemes.size());
        return 0;
    }
    std::printf("%s", core::usage_text(*core::find_command("loc")).c_str());
    return 2;
}

bool probe_ui_localized_assets() {
    struct ProbeResolver final : LocalizedAssetResolver {
        int live = 0;
        std::uint64_t next = 1;
        bool resolve(LocalizedAssetKind kind, std::string_view raw, ResolvedLocalizedAsset& out, std::string& reason) override {
            const std::string_view want = kind == LocalizedAssetKind::Font ? ".ttf" : kind == LocalizedAssetKind::Sprite ? ".png" : kind == LocalizedAssetKind::Audio ? ".wav" : ".mp4";
            if (raw.find("missing") != std::string_view::npos) { reason = "absent"; return false; }
            if (!raw.ends_with(want)) { reason = "wrong asset type"; return false; }
            out.kind = kind;
            out.asset_id = core::fnv1a64(raw);
            out.handle = next++;
            out.value = std::string(raw);
            ++live;
            return true;
        }
        void release(LocalizedAssetKind, std::uint64_t h) override { if (h != 0) --live; }
    };
    auto src = std::make_shared<text::LocalizationSource>();
    src->base_language = "en";
    (void)src->add_language("en", "English");
    auto& de = src->add_language("de", "German");
    de.fallbacks = {"en"};
    (void)src->define("a/font", text::TermType::Font);
    (void)src->define("a/sprite", text::TermType::Image);
    (void)src->define("a/audio", text::TermType::Audio);
    (void)src->define("a/video", text::TermType::Video);
    src->table("en")->entry("a/font").value = "fonts/en.ttf";
    src->table("en")->entry("a/sprite").value = "sprites/en.png";
    src->table("en")->entry("a/audio").value = "audio/en.wav";
    src->table("en")->entry("a/video").value = "movies/en.mp4";
    src->table("de")->entry("a/font").value = "fonts/de.ttf";
    src->table("de")->entry("a/sprite").value = "sprites/de.png";
    src->table("de")->entry("a/audio").value = "audio/wrong.png";
    src->table("de")->entry("a/video").value = "movies/de.mp4";
    auto mgr = std::make_shared<text::LocalizationManager>();
    mgr->add_source(src);
    if (!mgr->set_language("en")) return false;
    auto resolver = std::make_shared<ProbeResolver>();
    {
        Document doc;
        if (!doc.load_markup("<UI><Label name=\"t\" loc-font=\"a/font\" loc-audio=\"a/audio\" loc-video=\"a/video\"/><Image name=\"i\" loc-sprite=\"a/sprite\"/></UI>")) return false;
        doc.set_localization(mgr);
        doc.set_localized_asset_resolver(resolver);
        doc.set_size(200, 100);
        (void)doc.update();
        Element* t = doc.find("t");
        Element* i = doc.find("i");
        if (t == nullptr || i == nullptr || resolver->live != 4) return false;
        if (t->style().font_family != "fonts/en.ttf" || i->attribute("src") != "sprites/en.png") return false;
        if (!mgr->set_language("de")) return false;
        (void)doc.update();
        const ResolvedLocalizedAsset* aud = doc.localized_asset(*t, LocalizedAssetKind::Audio);
        if (resolver->live != 4 || t->style().font_family != "fonts/de.ttf" || i->attribute("src") != "sprites/de.png") return false;
        if (aud == nullptr || aud->value != "audio/en.wav" || !aud->fallback) return false;
        t->set_attribute("loc-font", "");
        t->set_attribute("loc-audio", "");
        t->set_attribute("loc-video", "");
        i->set_attribute("loc-sprite", "");
        (void)doc.update();
        if (resolver->live != 0 || !t->style().font_family.empty() || !i->attribute("src").empty()) return false;
        if (doc.localized_asset(*t, LocalizedAssetKind::Audio) != nullptr || doc.localized_asset(*t, LocalizedAssetKind::Video) != nullptr) return false;
    }
    return resolver->live == 0;
}

int cmd_loc(std::span<const std::string_view> given) {
    // the first bare -- ends the options: the arguments after it are positional, so a term or a text can be literally -h
    std::vector<std::string_view> own(given.begin(), given.end());
    if (const auto dashes = std::find(own.begin(), own.end(), std::string_view("--")); dashes != own.end()) own.erase(dashes);
    const std::span<const std::string_view> args(own);
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("loc")).c_str(), stdout); return 2; }
    if (const auto part = core::command_part("ui", args)) return part(args);
    const std::string_view sub = args[0];
    std::string error;
    if (sub == "create" && args.size() > 2) {
        text::LocalizationSource src;
        src.base_language = text::language_normalize(args[2]);
        (void)src.add_language(args[2]);
        if (!src.save(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("created %s with base language %s\n", std::string(args[1]).c_str(), src.base_language.c_str());
        return 0;
    }
    if (args.size() < 2) { std::printf("missing folder\n"); return 2; }
    text::LocalizationSource src;
    if (!src.load(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (sub == "add-language" && args.size() > 2) {
        std::string_view name, native;
        bool has_native = false;
        for (std::size_t i = 3; i < args.size(); ++i) {
            if (args[i] == "--native") {
                if (i + 1 >= args.size()) { std::printf("--native needs the language's own name for itself\n"); return 2; }
                native = args[++i];
                has_native = true;
            } else if (args[i].starts_with("--")) { std::printf("unknown option %s\n", std::string(args[i]).c_str()); return 2; }
            else if (name.empty()) name = args[i];
            else { std::printf("add-language takes one name\n"); return 2; }
        }
        // a language of the project takes the names given again
        const bool listed = src.language(args[2]) != nullptr;
        text::LanguageDefinition& l = src.add_language(args[2], name);
        if (listed && !name.empty()) l.name = std::string(name);
        if (has_native) l.native_name = std::string(native);
        if (!src.save(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("%s %s\n", listed ? "updated" : "added", std::string(args[2]).c_str());
        return 0;
    }
    if (sub == "set" && args.size() > 4) {
        text::TermDefinition& d = src.define(args[2]);
        for (std::size_t i = 5; i < args.size(); ++i) {
            if (args[i] == "--type" && i + 1 < args.size()) (void)text::parse_term_type(args[++i], d.type);
            else if (args[i] == "--desc" && i + 1 < args.size()) d.description = std::string(args[++i]);
            else if (args[i] == "--max-length" && i + 1 < args.size()) d.max_length = std::atoi(std::string(args[++i]).c_str());
        }
        if (src.language(args[3]) == nullptr) (void)src.add_language(args[3]);
        text::TermEntry& e = src.table(args[3])->entry(d.key);
        e.value = std::string(args[4]);
        for (std::size_t i = 5; i < args.size(); ++i) if (args[i] == "--plural" && i + 1 < args.size()) { const std::string_view spec = args[++i]; const std::size_t eq = spec.find('='); if (eq != std::string_view::npos) { bool found = false; for (text::PluralForm& f : e.plurals) if (f.key == spec.substr(0, eq)) { f.text = std::string(spec.substr(eq + 1)); found = true; } if (!found) e.plurals.push_back(text::PluralForm{std::string(spec.substr(0, eq)), std::string(spec.substr(eq + 1))}); } }
        if (!src.save(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("set %s [%s]\n", d.key.c_str(), std::string(args[3]).c_str());
        return 0;
    }
    if (sub == "show" && args.size() > 2) {
        const text::TermDefinition* d = src.term(args[2]);
        if (d == nullptr) { std::printf("no term %s\n", std::string(args[2]).c_str()); return 1; }
        std::printf("%s (%s)%s%s\n", d->key.c_str(), std::string(text::term_type_name(d->type)).c_str(), d->description.empty() ? "" : " - ", d->description.c_str());
        for (const text::LanguageDefinition& l : src.languages) { if (args.size() > 3 && !text::language_equal(l.code, args[3])) continue; const text::LanguageTable* t = src.table(l.code); const text::TermEntry* e = t != nullptr ? t->find(d->key) : nullptr; std::printf("  %-8s %s\n", l.code.c_str(), e != nullptr ? e->value.c_str() : "(missing)"); if (e != nullptr) for (const text::PluralForm& f : e->plurals) std::printf("           #%s %s\n", f.key.c_str(), f.text.c_str()); }
        return 0;
    }
    if (sub == "list") { for (const text::TermDefinition& d : src.terms) std::printf("%s\n", d.key.c_str()); std::printf("%zu terms, %zu languages\n", src.terms.size(), src.languages.size()); return 0; }
    if (sub == "scan" && args.size() > 2) {
        std::vector<std::string> paths(args.begin() + 2, args.end());
        const UsageReport r = scan_usages(src, paths);
        for (const TermUsage& u : r.usages) std::printf("  %s %s:%d (%s)\n", u.term.c_str(), u.file.c_str(), u.line, u.kind.c_str());
        for (const std::string& t : r.missing) std::printf("  missing term: %s\n", t.c_str());
        for (const std::string& t : r.unused) std::printf("  unused term: %s\n", t.c_str());
        std::printf("%zu usages, %zu missing, %zu unused\n", r.usages.size(), r.missing.size(), r.unused.size());
        return 0;
    }
    if (sub == "rename" && args.size() > 4) {
        std::vector<std::string> paths(args.begin() + 4, args.end());
        const std::vector<std::string> changed = rename_term(src, args[2], args[3], paths, error);
        if (!error.empty()) { std::printf("%s\n", error.c_str()); return 1; }
        if (!src.save(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (const std::string& f : changed) std::printf("  rewrote %s\n", f.c_str());
        std::printf("renamed %s to %s, %zu files updated\n", std::string(args[2]).c_str(), std::string(args[3]).c_str(), changed.size());
        return 0;
    }
    if (sub == "export" && args.size() > 2) {
        const std::string file(args[2]);
        bool ok;
        if (file.ends_with(".xlsx")) ok = platform::write_file(file, export_xlsx(src));
        else ok = platform::write_text(file, export_table(src, file.ends_with(".tsv") ? '\t' : ','));
        std::printf("%s %s\n", ok ? "exported" : "cannot write", file.c_str());
        return ok ? 0 : 1;
    }
    if (sub == "import" && args.size() > 2) {
        const std::string file(args[2]);
        const bool dry = args.size() > 3 && args[3] == "--dry-run";
        ImportDiff diff;
        bool ok;
        if (file.ends_with(".xlsx")) { std::vector<std::uint8_t> bytes; if (!platform::read_file(file, bytes)) { std::printf("cannot read %s\n", file.c_str()); return 1; } ok = import_xlsx(src, bytes, diff, error, !dry); }
        else { std::string text; if (!platform::read_text(file, text)) { std::printf("cannot read %s\n", file.c_str()); return 1; } ok = import_table(src, text, file.ends_with(".tsv") ? '\t' : ',', diff, error, !dry); }
        if (!ok) { std::printf("%s\n", error.c_str()); return 1; }
        for (const std::string& t : diff.added) std::printf("  + %s\n", t.c_str());
        for (const std::string& t : diff.changed) std::printf("  ~ %s\n", t.c_str());
        for (const std::string& t : diff.removed) std::printf("  - %s (not in the table, kept)\n", t.c_str());
        std::printf("%zu added, %zu changed, %zu cells%s\n", diff.added.size(), diff.changed.size(), diff.cells, dry ? " (dry run)" : "");
        if (!dry && !src.save(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
        return 0;
    }
    if (sub == "validate") {
        const std::vector<ValidationIssue> issues = validate_source(src);
        int errors = 0;
        for (const ValidationIssue& i : issues) { std::printf("  %s %s [%s]: %s\n", i.severity > 1 ? "error" : "warn ", i.term.c_str(), i.language.c_str(), i.message.c_str()); if (i.severity > 1) ++errors; }
        std::printf("%zu issues, %d errors\n", issues.size(), errors);
        return errors == 0 ? 0 : 1;
    }
    if (sub == "resolve" && args.size() > 3) {
        const std::string_view term = args[2];
        const std::string_view lang = args[3];
        std::string project_dir;
        std::string kind_text;
        bool as_json = false;
        for (std::size_t i = 4; i < args.size(); ++i) {
            if (args[i] == "--project" && i + 1 < args.size()) project_dir = std::string(args[++i]);
            else if (args[i] == "--kind" && i + 1 < args.size()) kind_text = std::string(args[++i]);
            else if (args[i] == "--json") as_json = true;
        }
        if (project_dir.empty()) { std::printf("missing --project <dir>\n"); return 2; }
        LocalizedAssetKind kind = LocalizedAssetKind::Sprite;
        if (!kind_text.empty()) {
            if (!parse_localized_asset_kind(kind_text, kind)) { std::printf("unknown asset kind %s\n", kind_text.c_str()); return 2; }
        } else if (const text::TermDefinition* def = src.term(term)) {
            if (def->type == text::TermType::Font) kind = LocalizedAssetKind::Font;
            else if (def->type == text::TermType::Image) kind = LocalizedAssetKind::Sprite;
            else if (def->type == text::TermType::Audio) kind = LocalizedAssetKind::Audio;
            else if (def->type == text::TermType::Video) kind = LocalizedAssetKind::Video;
        }
        assets::Database db(project_dir);
        if (!db.open()) { std::printf("cannot open project %s\n", project_dir.c_str()); return 1; }
        auto mgr = std::make_shared<text::LocalizationManager>();
        mgr->add_source(std::make_shared<text::LocalizationSource>(src));
        (void)mgr->set_language(lang);
        ProjectLocalizedAssetResolver resolver(&db, project_dir);
        ResolvedLocalizedAsset resolved;
        std::vector<std::string> diagnostics;
        const bool ok = resolve_localized_asset_term(*mgr, resolver, term, kind, resolved, &diagnostics, false);
        if (as_json) {
            core::json::Object o;
            o.emplace_back("ok", core::json::Value(ok));
            o.emplace_back("term", core::json::Value(std::string(term)));
            o.emplace_back("kind", core::json::Value(std::string(localized_asset_kind_name(kind))));
            o.emplace_back("language", core::json::Value(resolved.language));
            o.emplace_back("fallback", core::json::Value(resolved.fallback));
            o.emplace_back("asset_id", core::json::Value(resolved.asset_id != 0 ? assets::AssetId{resolved.asset_id}.str() : std::string()));
            o.emplace_back("value", core::json::Value(resolved.value));
            core::json::Array diags;
            for (const std::string& d : diagnostics) diags.emplace_back(d);
            o.emplace_back("diagnostics", core::json::Value(std::move(diags)));
            std::printf("%s\n", core::json::write_line(core::json::Value(std::move(o))).c_str());
        } else if (ok) {
            std::printf("%s [%s%s] -> %s%s\n", std::string(term).c_str(), resolved.language.c_str(), resolved.fallback ? " fallback" : "", resolved.value.c_str(),
                        resolved.asset_id != 0 ? (" (" + assets::AssetId{resolved.asset_id}.str() + ")").c_str() : "");
            for (const std::string& d : diagnostics) std::printf("  warning: %s\n", d.c_str());
        } else {
            for (const std::string& d : diagnostics) std::printf("  error: %s\n", d.c_str());
        }
        return ok ? 0 : 1;
    }
    if (sub == "voice") return cmd_loc_voice(src, args);
    std::printf("unknown loc subcommand\n");
    return 2;
}

}  // namespace
}  // namespace jage::ui

JAGE_COMMAND("loc", "ui", "localisation terms: create, set, scan, rename, export, import, validate, voices", "create <folder> <base-lang> | add-language <folder> <code> [name] [--native <name in the language>] | set <folder> <term> <lang> <text> [--type t] [--desc d] [--max-length n] "
             "[--plural key=text]... | show <folder> <term> [lang] | list <folder> | scan <folder> <path>... | rename <folder> <from> <to> <path>... | export "
             "<folder> <file.csv|.tsv|.xlsx> | import <folder> <file> [--dry-run] | validate <folder> | voice <folder> report [--language code] [--json] | "
             "voice <folder> scan [--pattern voice/{language}/{term}] [--accept] | voice <folder> bind <term> <lang> [clip] | voice <folder> speaker <term> [<speaker>] | voice <folder> track <term> <lang> [--json] | "
             "resolve <folder> <term> <lang> --project <dir> [--kind font|sprite|audio|video] [--json]; "
             "voice takes [--project dir]", &jage::ui::cmd_loc, None,
             {.values = "native type desc max-length plural language pattern kind",
              .paths = "project",
              .flags = "dry-run json accept",
              .start = [](auto a) -> std::size_t { return a[0] == "scan" || a[0] == "rename" ? a.size() : a[0] == "import" || a[0] == "export" ? 3 : 2; }});
JAGE_TEST_SCENE_PROBE("localized_assets", "ui", &jage::ui::probe_ui_localized_assets);
