// An exporter plug-in behind jage::build::Exporter: the C interface's calls, answers and JSON inputs (manual 28, "Exporter plug-ins").
#include "exporter_plugin.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <utility>

#include "jage/build/build.hpp"
#include "jage/build/exporter_plugin.h"
#include "jage/build/patch.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/library.hpp"

using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Value;

struct JageExportCall {
    std::string error;
    std::vector<std::pair<std::string, std::string>> answers;
    jage::core::json::Object* report = nullptr;
    std::vector<std::string>* lines = nullptr;
    std::vector<jage::build::LayoutFile>* files = nullptr;
    std::vector<std::vector<std::uint8_t>>* libraries = nullptr;
    const jage::build::WriteChanged* write = nullptr;
    jage::build::VerifyReport* verify = nullptr;

    [[nodiscard]] const std::string* first(std::string_view name) const {
        for (const auto& [k, v] : answers) if (k == name) return &v;
        return nullptr;
    }
    [[nodiscard]] std::vector<std::string> all(std::string_view name) const {
        std::vector<std::string> out;
        for (const auto& [k, v] : answers) if (k == name) out.push_back(v);
        return out;
    }
};

namespace {

std::string text(const char* s) { return s != nullptr ? std::string(s) : std::string(); }

extern "C" void host_error(JageExportCall* call, const char* message) { call->error = text(message); }
extern "C" void host_answer(JageExportCall* call, const char* name, const char* value) { call->answers.emplace_back(text(name), text(value)); }

extern "C" void host_report(JageExportCall* call, const char* key, const char* json) {
    Value v;
    jage::core::json::ParseError perr;
    if (call->report == nullptr) return;
    if (!jage::core::json::parse(text(json), v, perr)) { jage::core::emit(jage::core::Severity::Warning, "build", "an exporter plug-in reported " + text(key) + " with no JSON value: " + perr.message); return; }
    call->report->emplace_back(text(key), std::move(v));
}

extern "C" void host_line(JageExportCall* call, const char* line) { if (call->lines != nullptr) call->lines->push_back(text(line)); }

extern "C" int host_file(JageExportCall* call, int64_t index, const char* path, const char* cls, const uint8_t* bytes, uint64_t size, const char* source, uint32_t flags) {
    if (call->files == nullptr || path == nullptr || index < -1 || (index >= 0 && static_cast<std::uint64_t>(index) >= call->files->size())) return 0;
    jage::build::LayoutFile f;
    f.path = path;
    f.cls = cls != nullptr ? cls : "runtime";
    f.source = text(source);
    if (bytes != nullptr) f.bytes.assign(bytes, bytes + size);
    f.executable = (flags & JAGE_EXPORT_FILE_EXECUTABLE) != 0;
    f.code_signed = (flags & JAGE_EXPORT_FILE_CODE_SIGNED) != 0;
    if (index == -1) call->files->push_back(std::move(f));
    else (*call->files)[static_cast<std::size_t>(index)] = std::move(f);
    return 1;
}

extern "C" int host_drop(JageExportCall* call, int64_t index) {
    if (call->files == nullptr || index < 0 || static_cast<std::uint64_t>(index) >= call->files->size()) return 0;
    call->files->erase(call->files->begin() + static_cast<std::ptrdiff_t>(index));
    return 1;
}

extern "C" void host_bytes(JageExportCall* call, const uint8_t* data, uint64_t size) {
    if (call->libraries != nullptr) call->libraries->emplace_back(data, data + size);
}

extern "C" int host_write(JageExportCall* call, const char* path, const uint8_t* data, uint64_t size, uint32_t flags) {
    if (call->write == nullptr || path == nullptr) return 0;
    return (*call->write)(text(path), std::span<const std::uint8_t>(data, static_cast<std::size_t>(size)), (flags & JAGE_EXPORT_FILE_EXECUTABLE) != 0) ? 1 : 0;
}

extern "C" int host_verify_layout(JageExportCall* call, const char* layout, const char* public_key) {
    if (call->verify == nullptr) return 0;
    return jage::build::verify_build(text(layout), text(public_key), *call->verify, call->error) ? 1 : 0;
}

extern "C" void host_emit(int severity, const char* message) {
    jage::core::emit(severity >= 2 ? jage::core::Severity::Error : severity == 1 ? jage::core::Severity::Warning : jage::core::Severity::Info, "build", text(message));
}

// the host of one interface version: the functions are the same for every version
constexpr JageExporterHost host_of(std::uint32_t version) {
    return JageExporterHost{version, sizeof(JageExporterHost), &host_error, &host_answer, &host_report, &host_line, &host_file,
                            &host_drop, &host_bytes, &host_write, &host_verify_layout, &host_emit};
}
const JageExporterHost kHosts[] = {host_of(2), host_of(1)};
static_assert(JAGE_EXPORTER_PLUGIN_VERSION == 2 && JAGE_EXPORTER_PLUGIN_OLDEST == 1, "kHosts offers every version from the newest down to the oldest");

// The hook table's size up to the hooks of `version`.
constexpr std::size_t plugin_size(std::uint32_t version) { return version >= 2 ? sizeof(JageExporterPlugin) : offsetof(JageExporterPlugin, probe_host); }

}  // namespace

namespace jage::build::detail {
namespace {

std::string json_text(const Value& v) { return core::json::write(v); }

Value app_value(const AppSettings& a) {
    Object usage;
    for (const auto& [k, v] : a.usage) usage.emplace_back(k, Value(v));
    return Value(Object{{"name", Value(a.name)}, {"company", Value(a.company)}, {"version", Value(a.version)}, {"identifier", Value(a.identifier)},
                        {"category", Value(a.category)}, {"copyright", Value(a.copyright)}, {"icon", Value(a.icon)}, {"usage", Value(std::move(usage))},
                        {"orientation", Value(a.orientation)}, {"identifier_derived", Value(a.identifier_derived)}});
}

Value files_value(const std::vector<LayoutFile>& files) {
    Array a;
    for (const LayoutFile& f : files)
        a.emplace_back(Object{{"path", Value(f.path)}, {"cls", Value(f.cls)}, {"source", Value(f.source)}, {"size", Value(static_cast<std::uint64_t>(f.bytes.empty() ? f.size : f.bytes.size()))},
                              {"executable", Value(f.executable)}, {"code_signed", Value(f.code_signed)}});
    return Value(std::move(a));
}

Value result_value(const BuildResult& r) {
    Array files;
    for (const BuildFile& f : r.files) files.emplace_back(Object{{"path", Value(f.path)}, {"cls", Value(f.cls)}, {"hash", Value(f.hash.hex())}, {"size", Value(f.size)}});
    return Value(Object{{"layout", Value(r.layout)}, {"build_id", Value(r.build_id)}, {"signing", Value(r.signing)}, {"app", Value(r.app)}, {"executable", Value(r.executable)},
                        {"app_signing", Value(r.app_signing)}, {"files", Value(std::move(files))}});
}

Value input_value(const ExportInput& in) {
    Object o{{"project", Value(in.project)}, {"out", Value(in.out)}, {"runtime", Value(in.runtime)}};
    o.emplace_back("runtime_json", in.runtime_json != nullptr ? *in.runtime_json : Value());
    if (in.options != nullptr) {
        const BuildOptions& b = *in.options;
        Array options;
        for (const auto& [k, v] : b.exporter_options) options.emplace_back(Object{{"name", Value(k)}, {"value", Value(v)}});
        o.emplace_back("profile", Value(b.profile));
        o.emplace_back("release", Value(b.release));
        o.emplace_back("development", Value(b.development));
        o.emplace_back("server", Value(b.server));
        o.emplace_back("coreclr", Value(b.coreclr));
        o.emplace_back("sequence", Value(b.sequence));
        o.emplace_back("options", Value(std::move(options)));
    }
    return Value(std::move(o));
}

bool done(int ok, const JageExportCall& call, std::string& error, std::string_view what) {
    if (ok != 0) return true;
    error = call.error.empty() ? "the exporter plug-in's " + std::string(what) + " failed without a reason" : call.error;
    return false;
}

class PluginExporter;

class PluginJob final : public ExportJob {
public:
    explicit PluginJob(const JageExporterPlugin& p) : p_(p) {}
    ~PluginJob() override { if (job_ != nullptr && p_.job_end != nullptr) p_.job_end(job_); }
    PluginJob(const PluginJob&) = delete;
    PluginJob& operator=(const PluginJob&) = delete;

    void set_input(const ExportInput& input) override {
        ExportJob::set_input(input);
        if (job_ != nullptr && p_.job_input != nullptr) p_.job_input(job_, json_text(input_value(in_)).c_str());
    }
    bool check_options(std::string& error) override {
        if (p_.check_options == nullptr) return ExportJob::check_options(error);
        JageExportCall c;
        return done(p_.check_options(job(), &c), c, error, "check_options");
    }
    bool check_runtime(std::string& error) override {
        if (p_.check_runtime == nullptr) return ExportJob::check_runtime(error);
        JageExportCall c;
        return done(p_.check_runtime(job(), &c), c, error, "check_runtime");
    }
    bool prepare_shaders(bool plays, std::string_view graphics, BuildResult& result, std::string& error) override {
        if (p_.prepare_shaders == nullptr) return ExportJob::prepare_shaders(plays, graphics, result, error);
        JageExportCall c = into(result);
        return done(p_.prepare_shaders(job(), &c, plays ? 1 : 0, std::string(graphics).c_str()), c, error, "prepare_shaders");
    }
    bool open(const core::json::Value& settings, const AppSettings& app, std::string& error) override {
        if (p_.open == nullptr) return ExportJob::open(settings, app, error);
        JageExportCall c;
        return done(p_.open(job(), &c, json_text(settings).c_str(), json_text(app_value(app)).c_str()), c, error, "open");
    }
    std::string layout_folder() const override {
        if (p_.layout_folder == nullptr) return ExportJob::layout_folder();
        JageExportCall c;
        p_.layout_folder(job(), &c);
        return c.first("path") != nullptr ? *c.first("path") : std::string();
    }
    bool earlier_in_layout() const override { return p_.earlier_in_layout == nullptr ? ExportJob::earlier_in_layout() : p_.earlier_in_layout(job()) != 0; }
    bool runtime_file(std::string_view rel, LayoutFile& f) const override {
        if (!ExportJob::runtime_file(rel, f) || p_.runtime_file == nullptr) return true;
        JageExportCall c;
        if (p_.runtime_file(job(), &c, std::string(rel).c_str()) == 0) return false;
        if (const std::string* path = c.first("path")) f.path = *path;
        if (const std::string* x = c.first("executable")) f.executable = *x == "1";
        return true;
    }
    bool finish_runtime(std::vector<LayoutFile>& files, BuildResult& result, std::string& error) override {
        if (p_.finish_runtime == nullptr) return ExportJob::finish_runtime(files, result, error);
        JageExportCall c = into(result);
        c.files = &files;
        return done(p_.finish_runtime(job(), &c, json_text(files_value(files)).c_str()), c, error, "finish_runtime");
    }
    std::string module_folder() const override {
        if (p_.module_folder == nullptr) return ExportJob::module_folder();
        JageExportCall c;
        p_.module_folder(job(), &c);
        return c.first("path") != nullptr ? *c.first("path") : ExportJob::module_folder();
    }
    bool check_module(std::string_view name, std::string& error) const override {
        if (p_.check_module == nullptr) return ExportJob::check_module(name, error);
        JageExportCall c;
        return done(p_.check_module(job(), &c, std::string(name).c_str()), c, error, "check_module");
    }
    bool add_code(std::vector<LayoutFile>& files, const std::function<bool(const std::string&, const std::string&)>& add, std::string& error) override {
        if (p_.add_code == nullptr) return ExportJob::add_code(files, add, error);
        JageExportCall c;
        c.files = &files;
        if (!done(p_.add_code(job(), &c, json_text(files_value(files)).c_str()), c, error, "add_code")) return false;
        for (const std::string& code : c.all("code")) {
            Value v;
            core::json::ParseError perr;
            if (!core::json::parse(code, v, perr) || v.find("file") == nullptr || v.find("folder") == nullptr) { error = "the exporter plug-in's add_code answered code without {file, folder}"; return false; }
            if (!add(v.find("file")->as_string(), v.find("folder")->as_string())) return false;
        }
        return true;
    }
    std::string native_sdk() const override {
        if (p_.native_sdk == nullptr) return ExportJob::native_sdk();
        JageExportCall c;
        p_.native_sdk(job(), &c);
        return c.first("path") != nullptr ? *c.first("path") : std::string();
    }
    const StageLibraries* stage_libraries() override {
        if (p_.stage_libraries == nullptr) return ExportJob::stage_libraries();
        libraries_ = [this](std::span<const std::span<const std::uint8_t>> sources, std::span<const std::string> names, std::string_view cache, std::vector<std::vector<std::uint8_t>>& out,
                            std::string& error) {
            std::vector<const std::uint8_t*> data;
            std::vector<std::uint64_t> sizes;
            std::vector<const char*> name_ptrs;
            for (const auto& s : sources) { data.push_back(s.data()); sizes.push_back(s.size()); }
            for (const std::string& n : names) name_ptrs.push_back(n.c_str());
            JageExportCall c;
            c.libraries = &out;
            out.clear();
            if (!done(p_.stage_libraries(job(), &c, data.data(), sizes.data(), name_ptrs.data(), static_cast<std::uint32_t>(sources.size()), std::string(cache).c_str()), c, error, "stage_libraries")) return false;
            if (out.size() != sources.size()) { error = "the exporter plug-in made " + std::to_string(out.size()) + " shader libraries for " + std::to_string(sources.size()) + " stages"; return false; }
            return true;
        };
        return &libraries_;
    }
    bool finish_shaders(std::string_view cache, BuildResult& result, std::string& error) override {
        if (p_.finish_shaders == nullptr) return ExportJob::finish_shaders(cache, result, error);
        JageExportCall c = into(result);
        return done(p_.finish_shaders(job(), &c, std::string(cache).c_str()), c, error, "finish_shaders");
    }
    bool meta_files(std::vector<LayoutFile>& files, std::string& error) override {
        if (p_.meta_files == nullptr) return ExportJob::meta_files(files, error);
        JageExportCall c;
        c.files = &files;
        return done(p_.meta_files(job(), &c, json_text(files_value(files)).c_str()), c, error, "meta_files");
    }
    std::vector<std::string> notice_features() const override {
        if (p_.notice_features == nullptr) return ExportJob::notice_features();
        JageExportCall c;
        p_.notice_features(job(), &c);
        return c.all("feature");
    }
    void owned(std::set<std::string>& listed) const override {
        if (p_.owned == nullptr) return ExportJob::owned(listed);
        JageExportCall c;
        p_.owned(job(), &c);
        for (const std::string& path : c.all("path")) listed.insert(path);
    }
    bool reserved(std::string_view path) const override { return p_.reserved == nullptr ? ExportJob::reserved(path) : p_.reserved(job(), std::string(path).c_str()) != 0; }
    bool keep(std::string_view path) const override { return p_.keep == nullptr ? ExportJob::keep(path) : p_.keep(job(), std::string(path).c_str()) != 0; }
    bool earlier_own(std::string_view path, bool earlier) const override {
        return p_.earlier_own == nullptr ? ExportJob::earlier_own(path, earlier) : p_.earlier_own(job(), std::string(path).c_str(), earlier ? 1 : 0) != 0;
    }
    bool finish_layout(BuildResult& result, const WriteChanged& write, std::string& error) override {
        if (p_.finish_layout == nullptr) return ExportJob::finish_layout(result, write, error);
        JageExportCall c = into(result);
        c.write = &write;
        if (!done(p_.finish_layout(job(), &c, json_text(result_value(result)).c_str()), c, error, "finish_layout")) return false;
        take(c, result);
        return true;
    }
    bool prepare_seal(bool rebase, bool changed, const std::vector<LayoutFile>& files, const BuildResult& result, std::string& error) override {
        if (p_.prepare_seal == nullptr) return ExportJob::prepare_seal(rebase, changed, files, result, error);
        JageExportCall c;
        return done(p_.prepare_seal(job(), &c, rebase ? 1 : 0, changed ? 1 : 0, json_text(files_value(files)).c_str(), json_text(result_value(result)).c_str()), c, error, "prepare_seal");
    }
    bool seal(bool rebased, bool release, BuildResult& result, std::string& stage, std::string& error) override {
        if (p_.seal == nullptr) return ExportJob::seal(rebased, release, result, stage, error);
        JageExportCall c = into(result);
        if (!done(p_.seal(job(), &c, rebased ? 1 : 0, release ? 1 : 0, json_text(result_value(result)).c_str()), c, error, "seal")) return false;
        take(c, result);
        if (const std::string* s = c.first("stage")) stage = *s;
        return true;
    }
    bool package(BuildResult& result, std::string& stage, std::string& error) override {
        if (p_.package == nullptr) return ExportJob::package(result, stage, error);
        JageExportCall c = into(result);
        if (!done(p_.package(job(), &c, json_text(result_value(result)).c_str()), c, error, "package")) return false;
        take(c, result);
        if (const std::string* s = c.first("stage")) stage = *s;
        return true;
    }

private:
    // the plug-in's job, started at its first hook with the input the build has by then
    void* job() const {
        if (job_ == nullptr && p_.job_start != nullptr) job_ = p_.job_start(json_text(input_value(in_)).c_str());
        return job_;
    }
    static JageExportCall into(BuildResult& result) {
        JageExportCall c;
        c.report = &result.report;
        c.lines = &result.report_lines;
        return c;
    }
    static void take(const JageExportCall& c, BuildResult& result) {
        if (const std::string* v = c.first("app")) result.app = *v;
        if (const std::string* v = c.first("executable")) result.executable = *v;
        if (const std::string* v = c.first("app_signing")) result.app_signing = *v;
    }

    const JageExporterPlugin& p_;
    mutable void* job_ = nullptr;
    StageLibraries libraries_;
};

class PluginExporter final : public Exporter {
public:
    PluginExporter(platform::Library library, const JageExporterPlugin& p, std::string module) : library_(std::move(library)), p_(p), module_(std::move(module)) {
        name_ = text(p.name);
        display_ = text(p.display_name);
        family_ = text(p.family);
        library_ext_ = p.library_extension != nullptr ? p.library_extension : ".so";
        symbols_ext_ = p.symbols_extension != nullptr ? p.symbols_extension : ".so.dbg";
        for (std::uint32_t i = 0; i < p.option_count && p.options != nullptr; ++i) {
            const std::string& n = keep_string(text(p.options[i].name));
            const std::string& v = keep_string(text(p.options[i].value));
            options_.push_back(ExporterOption{n, v});
        }
        for (std::uint32_t i = 0; i < p.refused_count && p.refused != nullptr; ++i) refused_.emplace_back(keep_string(text(p.refused[i])));
        refused_reason_ = text(p.refused_reason);
    }
    std::string_view name() const override { return name_; }
    std::string_view display_name() const override { return display_; }
    std::string_view family() const override { return family_; }
    bool server() const override { return p_.server != 0; }
    std::span<const ExporterOption> options() const override { return options_; }
    RefusedOptions refused() const override { return {refused_, refused_reason_}; }
    CensusTraits census(std::string_view host) const override {
        if (p_.census == nullptr) return Exporter::census(host);
        JageExportCall c;
        p_.census(&c, std::string(host).c_str());
        CensusTraits t;
        t.retarget = c.first("retarget") != nullptr && *c.first("retarget") == "1";
        if (const std::string* v = c.first("target")) t.target = keep_string(*v);
        if (const std::string* v = c.first("limits")) t.limits = keep_string(*v);
        if (const std::string* v = c.first("refused")) t.refused = *v;
        return t;
    }
    bool host_notices() const override { return p_.host_notices != 0; }
    std::string csharp_refused(std::string_view host) const override {
        if (p_.csharp_refused == nullptr) return Exporter::csharp_refused(host);
        JageExportCall c;
        p_.csharp_refused(&c, std::string(host).c_str());
        return c.first("refused") != nullptr ? *c.first("refused") : std::string();
    }
    bool csharp_from_engine() const override { return p_.csharp_from_engine != 0; }
    std::string_view library_extension() const override { return library_ext_; }
    std::string_view symbols_extension() const override { return symbols_ext_; }
    std::string native_game_file() const override {
        if (p_.native_game_file == nullptr) return Exporter::native_game_file();
        JageExportCall c;
        p_.native_game_file(&c);
        return c.first("path") != nullptr ? *c.first("path") : Exporter::native_game_file();
    }
    bool native_target(const NativeGame& game, const core::json::Value& aot, NativeTarget& out, std::string& error) const override {
        if (p_.native_target == nullptr) return Exporter::native_target(game, aot, out, error);
        Array assemblies, libraries;
        for (const std::string& a : game.assemblies) assemblies.emplace_back(a);
        for (const std::string& l : game.libraries) libraries.emplace_back(l);
        const Value g(Object{{"assemblies", Value(std::move(assemblies))}, {"libraries", Value(std::move(libraries))}, {"runtime", Value(game.runtime)}, {"platform", Value(game.platform)},
                             {"platform_sdk", Value(game.platform_sdk)}, {"gc_profile", Value(game.gc_profile)}});
        JageExportCall c;
        if (!done(p_.native_target(&c, json_text(g).c_str(), json_text(aot).c_str()), c, error, "native_target")) return false;
        if (const std::string* v = c.first("project")) out.project = *v;
        if (const std::string* v = c.first("key")) out.key = *v;
        out.properties = c.all("property");
        return true;
    }
    Store default_store() const override {
        if (p_.default_store == nullptr) return Exporter::default_store();
        JageExportCall c;
        p_.default_store(&c);
        Store s;
        if (const std::string* v = c.first("store"); v != nullptr && parse_store(*v, s)) return s;
        return Exporter::default_store();
    }
    bool verifies(std::string_view path) const override { return p_.verifies == nullptr ? Exporter::verifies(path) : p_.verifies(std::string(path).c_str()) != 0; }
    bool verify(std::string_view path, std::string_view public_key, VerifyReport& out, std::string& error) const override {
        if (p_.verify == nullptr) return Exporter::verify(path, public_key, out, error);
        JageExportCall c;
        c.verify = &out;
        if (!done(p_.verify(&c, std::string(path).c_str(), std::string(public_key).c_str()), c, error, "verify")) return false;
        for (const std::string& m : c.all("mismatch")) out.mismatches.push_back(m);
        return true;
    }
    bool check_settings(const AppSettings& settings, std::string& error) const override {
        if (p_.check_settings == nullptr) return Exporter::check_settings(settings, error);
        JageExportCall c;
        return done(p_.check_settings(&c, json_text(app_value(settings)).c_str()), c, error, "check_settings");
    }
    std::string derived_setting(std::string_view field, const AppSettings& settings) const override {
        if (p_.derived_setting == nullptr) return Exporter::derived_setting(field, settings);
        JageExportCall c;
        p_.derived_setting(&c, std::string(field).c_str(), json_text(app_value(settings)).c_str());
        return c.first("value") != nullptr ? *c.first("value") : std::string();
    }
    std::string earlier_layout(std::string_view folder, const platform::FileInfo& entry) const override {
        if (p_.earlier_layout == nullptr) return Exporter::earlier_layout(folder, entry);
        JageExportCall c;
        p_.earlier_layout(&c, std::string(folder).c_str(), entry.name.c_str(), entry.directory ? 1 : 0);
        return c.first("layout") != nullptr ? *c.first("layout") : std::string();
    }
    bool earlier_packaging(std::string_view earlier, std::string_view out, std::string_view path) const override {
        return p_.earlier_packaging == nullptr ? Exporter::earlier_packaging(earlier, out, path)
                                               : p_.earlier_packaging(std::string(earlier).c_str(), std::string(out).c_str(), std::string(path).c_str()) != 0;
    }
    bool check_rebase(std::string_view layout, std::string& error) const override {
        if (p_.check_rebase == nullptr) return Exporter::check_rebase(layout, error);
        JageExportCall c;
        return done(p_.check_rebase(&c, std::string(layout).c_str()), c, error, "check_rebase");
    }
    bool rebased(std::string_view layout, std::string_view build_id, bool seal_follows, std::vector<std::string>& warnings, std::string& error) const override {
        if (p_.rebased == nullptr) return Exporter::rebased(layout, build_id, seal_follows, warnings, error);
        JageExportCall c;
        if (!done(p_.rebased(&c, std::string(layout).c_str(), std::string(build_id).c_str()), c, error, "rebased")) return false;
        for (const std::string& w : c.all("warning")) warnings.push_back(w);
        return true;
    }
    std::vector<HostTool> host_tools(const core::json::Value& runtime) const override {
        if (p_.host_tools == nullptr) return Exporter::host_tools(runtime);
        JageExportCall c;
        p_.host_tools(&c, json_text(runtime).c_str());
        std::vector<HostTool> tools;
        for (const std::string& t : c.all("tool")) {
            Value v;
            core::json::ParseError perr;
            if (!core::json::parse(t, v, perr)) continue;
            const auto member = [&](const char* k) { return v.find(k) != nullptr ? v.find(k)->as_string() : std::string(); };
            tools.push_back(HostTool{member("name"), member("version"), member("purpose")});
        }
        return tools;
    }
    bool probe_host(const core::json::Value& runtime, std::vector<core::Finding>& findings) const override {
        if (p_.probe_host == nullptr) return false;
        JageExportCall c;
        p_.probe_host(&c, json_text(runtime).c_str());
        const std::vector<core::Finding> read = plugin_findings(c.all("finding"));
        findings.insert(findings.end(), read.begin(), read.end());
        return true;
    }
    [[nodiscard]] const std::string& module() const noexcept { return module_; }

protected:
    std::unique_ptr<ExportJob> make_job() const override { return std::make_unique<PluginJob>(p_); }

private:
    // strings whose views the traits hand out, kept for the exporter's life
    const std::string& keep_string(const std::string& s) const {
        const std::lock_guard<std::mutex> lock(strings_mutex_);
        return *strings_.insert(s).first;
    }

    platform::Library library_;
    const JageExporterPlugin p_;  // a copy, the hooks past the plug-in's version null
    std::string module_, name_, display_, family_, library_ext_, symbols_ext_, refused_reason_;
    std::vector<ExporterOption> options_;
    std::vector<std::string_view> refused_;
    mutable std::mutex strings_mutex_;
    mutable std::set<std::string> strings_;
};

std::mutex& loaded_mutex() { static std::mutex m; return m; }
std::deque<std::unique_ptr<PluginExporter>>& loaded() { static std::deque<std::unique_ptr<PluginExporter>> list; return list; }

}  // namespace

std::vector<core::Finding> plugin_findings(std::span<const std::string> answers) {
    using Severity = core::Finding::Severity;
    std::vector<core::Finding> out;
    std::vector<std::string> problems;
    std::set<std::string> ids;
    for (std::size_t i = 0; i < answers.size(); ++i) {
        if (i == kMaxPluginFindings) { problems.push_back(std::to_string(answers.size()) + " findings, of which a host reads the first " + std::to_string(kMaxPluginFindings)); break; }
        const std::string& text = answers[i];
        Value v;
        core::json::ParseError perr;
        const auto member = [&](const char* k) { const Value* m = v.find(k); return m != nullptr && m->type() == core::json::Type::String ? m->as_string() : std::string(); };
        const bool parsed = core::json::parse(text, v, perr) && v.type() == core::json::Type::Object;
        const std::string id = parsed ? member("id") : std::string(), severity = parsed ? member("severity") : std::string();
        const bool plain = !id.empty() && id.size() <= 64 && std::all_of(id.begin(), id.end(), [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-'; });
        const std::string shown = core::finding_text(text, 200);
        if (!plain || (severity != "ok" && severity != "warning" && severity != "error")) { problems.push_back("no plain id and the severity ok, warning or error: " + shown); continue; }
        if (id == "exporter" || id == "csharp" || id == "tools" || id == "plugin-finding") { problems.push_back("the id " + id + ", which jage doctor reports itself: " + shown); continue; }
        if (!ids.insert(id).second) { problems.push_back("the id " + id + " twice"); continue; }
        core::Finding f;
        f.id = id;
        f.severity = severity == "ok" ? Severity::Ok : severity == "warning" ? Severity::Warning : Severity::Error;
        f.summary = core::finding_text(member("summary"));
        f.detail = core::finding_text(member("detail"));
        f.fix = core::finding_text(member("fix"));
        out.push_back(std::move(f));
    }
    if (!problems.empty()) {
        core::Finding f;
        f.id = "plugin-finding";
        f.severity = Severity::Error;
        f.summary = "the exporter plug-in answered " + std::to_string(problems.size()) + (problems.size() == 1 ? " finding" : " findings") + " that jage doctor does not read";
        for (const std::string& problem : problems) f.detail += (f.detail.empty() ? "" : "; ") + problem;
        f.detail = core::finding_text(f.detail, 2048);
        f.fix = "install the export package built for this engine";
        out.push_back(std::move(f));
    }
    return out;
}

bool plugin_exporter(std::string_view platform_name) {
    const std::lock_guard<std::mutex> lock(loaded_mutex());
    for (const auto& e : loaded()) if (e->name() == platform_name) return true;
    return false;
}

const Exporter* load_exporter_plugin(const std::string& module, std::string_view platform_name, std::string& error) {
    platform::Library library;
    if (!library.open(module, error)) { error = "the exporter plug-in " + module + " does not load: " + error; return nullptr; }
    const auto entry = reinterpret_cast<JageExporterPluginEntry>(library.symbol(JAGE_EXPORTER_PLUGIN_ENTRY));
    if (entry == nullptr) { error = "the exporter plug-in " + module + " exports no " + std::string(JAGE_EXPORTER_PLUGIN_ENTRY); return nullptr; }
    // the newest host first, then each older one: a plug-in built for an older interface may refuse a newer host
    const JageExporterPlugin* p = nullptr;
    const JageExporterHost* offered = nullptr;
    for (const JageExporterHost& h : kHosts)
        if ((p = entry(&h)) != nullptr) { offered = &h; break; }
    const std::string versions = std::to_string(JAGE_EXPORTER_PLUGIN_OLDEST) + " to " + std::to_string(JAGE_EXPORTER_PLUGIN_VERSION);
    if (p == nullptr) { error = "the exporter plug-in " + module + " serves no host of interface versions " + versions + ": install the package built for this engine"; return nullptr; }
    if (p->version < JAGE_EXPORTER_PLUGIN_OLDEST || p->version > offered->version) {
        error = "the exporter plug-in " + module + " implements interface version " + std::to_string(p->version) + ", this jage loads versions " + versions + ": install the package built for this engine";
        return nullptr;
    }
    if (p->size < plugin_size(p->version)) { error = "the exporter plug-in " + module + " is smaller than interface version " + std::to_string(p->version) + "'s"; return nullptr; }
    if (p->name == nullptr || p->display_name == nullptr || p->family == nullptr) { error = "the exporter plug-in " + module + " names no platform, display name or family"; return nullptr; }
    if (platform_name != p->name) { error = "the exporter plug-in " + module + " is the exporter of " + std::string(p->name) + ", its package is of " + std::string(platform_name); return nullptr; }
    JageExporterPlugin hooks{};
    std::memcpy(&hooks, p, plugin_size(p->version));
    auto exporter = std::make_unique<PluginExporter>(std::move(library), hooks, module);
    const std::lock_guard<std::mutex> lock(loaded_mutex());
    if (!register_exporter(*exporter)) { error = "an exporter of " + std::string(platform_name) + " is registered already"; return nullptr; }
    loaded().push_back(std::move(exporter));
    return loaded().back().get();
}

}  // namespace jage::build::detail
