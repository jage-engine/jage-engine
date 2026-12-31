#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace t = jage::test;

namespace {

const std::vector<std::uint8_t> kFrames = {1, 2, 3, 4, 5, 6, 7, 8};

struct Env {
    std::string name, old;
    bool had = false;
    Env(const char* n, const char* value) : name(n), had(p::get_env(n, old)) { set(value); }
    Env(const Env&) = delete;
    Env& operator=(const Env&) = delete;
    ~Env() { if (had) (void)p::set_env(name, old); else (void)p::unset_env(name); }
    void set(const char* value) const { if (value != nullptr) (void)p::set_env(name, value); else (void)p::unset_env(name); }
};

// Runs the child test below with the two variables as given; the reference dir is private to this process.
struct Child {
    t::TempDir dir_owner{"reference-test", false};
    std::string dir = dir_owner.path(), file;
    p::ProcessResult result;
    explicit Child(std::string_view suffix = "") {
        file = p::join(p::join(dir, "ref"), "frames-" + std::to_string(p::current_process_id()) + std::string(suffix) + ".rgba");
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() {
        (void)p::remove_file(t::reference_actual_path(file, p::executable_directory()));
    }
    int run(const char* write_switch, const char* ci, const char* exact = nullptr) {
        const Env a("JAGE_WRITE_REFERENCES", write_switch), b("CI", ci), c("JAGE_REFERENCE_CHILD", file.c_str()), d("JAGE_EXACT_REFERENCES", exact);
        const std::string_view args[] = {"child"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, result));
        return result.exit_code;
    }
};

}  // namespace

// The child of the tests below: a test that loads the reference named in JAGE_REFERENCE_CHILD, as every reference test does.
JAGE_TEST(child, loads_the_reference_in_the_environment) {
    std::string file;
    if (!p::get_env("JAGE_REFERENCE_CHILD", file)) return;
    std::vector<std::uint8_t> reference;
    if (t::load_reference(file, kFrames, reference, true)) std::printf("    loaded %zu bytes\n", reference.size());
}

// A test whose reference file is missing fails, names the file and leaves its frames beside the build: nothing is written into the source tree.
JAGE_TEST(reference, a_missing_reference_fails_names_the_file_and_leaves_the_frames_beside_the_build) {
    Child child;
    JAGE_CHECK(child.run(nullptr, nullptr) == 1);
    JAGE_CHECK(child.result.stdout_text.find("FAIL") != std::string::npos);
    JAGE_CHECK(child.result.stdout_text.find(child.file) != std::string::npos);
    JAGE_CHECK(!p::exists(child.file));
    std::vector<std::uint8_t> kept;
    JAGE_CHECK(p::read_file(t::reference_actual_path(child.file, p::executable_directory()), kept) && kept == kFrames);
}

// A GL file that does not exist is a `no_gles` stem: the case skips with one line naming the file and the reason, keeps no frames, and the switch writes it.
JAGE_TEST(reference, a_missing_gl_reference_skips_with_no_gles_and_the_switch_writes_it) {
    Child child(".gles");
    JAGE_CHECK(child.run(nullptr, "true") == 0);
    JAGE_CHECK(child.result.stdout_text.find("skipped: the reference " + child.file + " does not exist (no_gles: ") != std::string::npos);
    JAGE_CHECK(child.result.stdout_text.find("FAIL") == std::string::npos);
    JAGE_CHECK(!p::exists(child.file) && !p::exists(t::reference_actual_path(child.file, p::executable_directory())));
    std::vector<std::uint8_t> reference;
    JAGE_CHECK(t::read_reference(child.file, reference).outcome == t::ReferenceOutcome::Skipped && reference.empty());
    JAGE_CHECK(child.run("1", nullptr) == 0 && child.result.stdout_text.find("wrote the reference " + child.file) != std::string::npos);
    JAGE_CHECK(child.run(nullptr, nullptr) == 0 && child.result.stdout_text.find("loaded 8 bytes") != std::string::npos);
    JAGE_CHECK(t::read_reference(child.file, reference) && reference == kFrames);
    JAGE_CHECK(t::gles_reference("a/b.gles.rgba") && !t::gles_reference("a/b.vulkan.rgba") && !t::gles_reference("a/gles.rgba") && !t::gles_reference("a.gles/b.rgba"));
}

// JAGE_WRITE_REFERENCES writes the reference of the backend, says so and compares nothing; empty and 0 leave it off.
JAGE_TEST(reference, the_switch_writes_the_reference_and_says_so) {
    Child child;
    JAGE_CHECK(child.run("0", nullptr) == 1 && child.run("", nullptr) == 1 && !p::exists(child.file));
    JAGE_CHECK(child.run("1", nullptr) == 0);
    JAGE_CHECK(child.result.stdout_text.find("wrote the reference " + child.file) != std::string::npos);
    std::vector<std::uint8_t> written;
    JAGE_CHECK(p::read_file(child.file, written) && written == kFrames);
    JAGE_CHECK(child.run(nullptr, nullptr) == 0);  // the next run compares against it
    JAGE_CHECK(child.result.stdout_text.find("loaded 8 bytes") != std::string::npos);
}

// CI ignores the switch: a checkout there is shared by every job, so no job writes a reference into it.
JAGE_TEST(reference, ci_ignores_the_switch_and_writes_nothing_into_the_source_tree) {
    Child child;
    JAGE_CHECK(child.run("1", "true") == 1);
    JAGE_CHECK(child.result.stdout_text.find("ignored in CI") != std::string::npos);
    JAGE_CHECK(child.result.stdout_text.find(child.file) != std::string::npos);
    JAGE_CHECK(!p::exists(child.file));
}

// A file the backends share belongs to the backend that made it: another backend's switch does not overwrite it.
JAGE_TEST(reference, the_exact_switch_fails_a_reference_one_level_off) {
    Child child;
    std::vector<std::uint8_t> off = kFrames;
    off[5] = static_cast<std::uint8_t>(off[5] + 1);
    JAGE_CHECK(p::create_directories(p::parent_path(child.file)) && p::write_file(child.file, off));
    JAGE_CHECK(child.run(nullptr, nullptr) == 0);  // without it the caller's tolerance decides
    JAGE_CHECK(child.run(nullptr, nullptr, "1") == 1);
    JAGE_CHECK(child.result.stdout_text.find("1 of 8 bytes differ from the reference " + child.file) != std::string::npos);
    JAGE_CHECK(p::write_file(child.file, kFrames) && child.run(nullptr, nullptr, "1") == 0);
}

JAGE_TEST(reference, a_shared_file_is_not_overwritten_by_the_switch) {
    const t::TempDir dir_tmp("reference-shared", false);
    const std::string& dir = dir_tmp.path();
    const std::string file = p::join(dir, "shared.rgba");
    const t::ReferencePolicy writes{true, false, false, {}};
    std::vector<std::uint8_t> reference;
    t::ReferenceFetch fetched = t::fetch_reference(writes, file, dir, kFrames, reference, false);
    JAGE_CHECK(fetched.outcome == t::ReferenceOutcome::Missing && !p::exists(file) && fetched.note.find("shared with another backend") != std::string::npos);
    JAGE_CHECK(p::create_directories(dir) && p::write_file(file, std::vector<std::uint8_t>{9, 9}));
    fetched = t::fetch_reference(writes, file, dir, kFrames, reference, false);
    std::vector<std::uint8_t> after;
    JAGE_CHECK(fetched.outcome == t::ReferenceOutcome::Loaded && reference == (std::vector<std::uint8_t>{9, 9}) && p::read_file(file, after) && after == reference);
    (void)p::remove_directory(dir);
}

// A hardware Direct3D 12 adapter beside WARP's file: 8 levels a pixel, 0.01 percent of the pixels farther, none beyond 32; the writer stays exact.
JAGE_TEST(reference, a_hardware_adapter_compares_by_the_hardware_rule_and_the_writer_exactly) {
    const std::vector<std::uint8_t> file(320 * 180 * 4, 100);  // 57,600 pixels: five may be beyond 8 levels
    std::vector<std::uint8_t> frame = file;
    frame[1] = 108;
    t::ReferenceDifference hard = t::compare_with_reference(frame, file, 4, t::ReferenceAdapter::Hardware), writer = t::compare_with_reference(frame, file, 4, t::ReferenceAdapter::Writer);
    JAGE_CHECK(hard.holds && hard.pixels == 0 && hard.allowed == 5 && hard.bytes == 1 && !writer.holds && writer.bytes == 1);
    for (std::size_t px = 1; px <= 5; ++px) frame[px * 4] = 132;
    hard = t::compare_with_reference(frame, file, 4, t::ReferenceAdapter::Hardware);
    JAGE_CHECK(hard.holds && hard.pixels == 5 && hard.beyond == 0);
    frame[6 * 4 + 2] = 91;
    hard = t::compare_with_reference(frame, file, 4, t::ReferenceAdapter::Hardware);
    JAGE_CHECK(!hard.holds && hard.pixels == 6 && hard.beyond == 0);
    frame[6 * 4 + 2] = 100;
    frame[4] = 133;
    hard = t::compare_with_reference(frame, file, 4, t::ReferenceAdapter::Hardware);
    JAGE_CHECK(!hard.holds && hard.pixels == 5 && hard.beyond == 1);
    frame.resize(frame.size() - 4);
    JAGE_CHECK(!t::compare_with_reference(frame, file, 4, t::ReferenceAdapter::Hardware).holds && !t::compare_with_reference(frame, file, 4, t::ReferenceAdapter::Writer).holds);
    JAGE_CHECK(t::compare_with_reference(file, file, 0, t::ReferenceAdapter::Writer).holds);
}

// JAGE_EXTERNAL_REFERENCE_DIR redirects a port's backend-owned references to the port's tree while shared files stay in the engine tree.
JAGE_TEST(reference, external_reference_dir_reads_and_writes_port_files_outside_the_engine_tree) {
    const t::TempDir tmp("reference-external-dir", false);
    const std::string engine_root = p::join(tmp.path(), "engine-repo");
    const std::string port_root = p::join(tmp.path(), "port-repo");
    const std::string actual_dir = p::join(tmp.path(), "actual");
    JAGE_CHECK(p::create_directories(actual_dir));

    const std::string engine_owned = p::join(engine_root, "engine/renderer/tests/ref/scene.fixture.rgba");
    const std::string port_owned = p::join(port_root, "engine/renderer/tests/ref/scene.fixture.rgba");
    JAGE_CHECK(t::external_reference_path(engine_owned, port_root) == p::normalize(port_owned));
    JAGE_CHECK(t::external_reference_path(port_owned, port_root) == p::normalize(port_owned));
    JAGE_CHECK(t::external_reference_path("/tmp/custom/frame.fixture.rgba", port_root) == p::normalize(p::join(port_root, "frame.fixture.rgba")));

    std::vector<std::uint8_t> reference;
    const t::ReferencePolicy read_only{false, false, false, port_root};
    t::ReferenceFetch missing = t::fetch_reference(read_only, engine_owned, actual_dir, kFrames, reference, true);
    JAGE_CHECK(missing.outcome == t::ReferenceOutcome::Missing && missing.note.find(p::normalize(port_owned)) != std::string::npos);
    JAGE_CHECK(!p::exists(engine_owned) && !p::exists(port_owned));

    const t::ReferencePolicy ci_write{true, true, false, port_root};
    t::ReferenceFetch ci_refused = t::fetch_reference(ci_write, engine_owned, actual_dir, kFrames, reference, true);
    JAGE_CHECK(ci_refused.outcome == t::ReferenceOutcome::Missing && ci_refused.note.find("ignored in CI") != std::string::npos);
    JAGE_CHECK(!p::exists(engine_owned) && !p::exists(port_owned));

    const t::ReferencePolicy write_port{true, false, false, port_root};
    t::ReferenceFetch written = t::fetch_reference(write_port, engine_owned, actual_dir, kFrames, reference, true);
    JAGE_CHECK(written.outcome == t::ReferenceOutcome::Written && written.note.find(p::normalize(port_owned)) != std::string::npos);
    JAGE_CHECK(!p::exists(engine_owned) && p::exists(port_owned));

    t::ReferenceFetch loaded = t::fetch_reference(read_only, engine_owned, actual_dir, kFrames, reference, true);
    JAGE_CHECK(loaded.outcome == t::ReferenceOutcome::Loaded && reference == kFrames);

    // Shared files stay in the engine tree and are never overwritten under JAGE_EXTERNAL_REFERENCE_DIR.
    const std::string engine_shared = p::join(engine_root, "engine/rhi/tests/ref/clear.rgba");
    const std::string port_shared = p::join(port_root, "engine/rhi/tests/ref/clear.rgba");
    const std::vector<std::uint8_t> shared_bytes = {10, 20, 30, 40};
    JAGE_CHECK(p::create_directories(p::parent_path(engine_shared)) && p::write_file(engine_shared, shared_bytes));
    t::ReferenceFetch shared_loaded = t::fetch_reference(write_port, engine_shared, actual_dir, kFrames, reference, false);
    JAGE_CHECK(shared_loaded.outcome == t::ReferenceOutcome::Loaded && reference == shared_bytes && !p::exists(port_shared));

    // Environment-backed load_reference and read_reference pick up JAGE_EXTERNAL_REFERENCE_DIR.
    const Env ext_env("JAGE_EXTERNAL_REFERENCE_DIR", port_root.c_str());
    const Env write_env("JAGE_WRITE_REFERENCES", nullptr);
    const Env ci_env("CI", nullptr);
    reference.clear();
    JAGE_CHECK(t::load_reference(engine_owned, kFrames, reference, true) && reference == kFrames);
    reference.clear();
    JAGE_CHECK(t::read_reference(engine_owned, reference) && reference == kFrames);
    reference.clear();
    JAGE_CHECK(t::read_reference(engine_shared, reference) && reference == shared_bytes);
}

JAGE_TEST(reference, reference_dump_sanitizes_drive_colons_and_warns_on_write_failure) {
    // 1. reference_dump_name maps '/', '\', ':' and Windows-illegal filename characters to '_'.
    const std::string backslashes = t::reference_dump_name("C:\\work\\engine\\renderer\\tests\\ref\\scene.d3d12.rgba");
    const std::string slashes = t::reference_dump_name("C:/work/engine/renderer/tests/ref/scene.d3d12.rgba");
    JAGE_CHECK(backslashes == "C__work_engine_renderer_tests_ref_scene.d3d12.rgba" && slashes == backslashes);
    JAGE_CHECK(t::reference_dump_name("D:\\a*b?c\"d<e>f|g.rgba") == "D__a_b_c_d_e_f_g.rgba");
    JAGE_CHECK(t::reference_dump_name("/work/ref/frame.rgba") == "_work_ref_frame.rgba");
    JAGE_CHECK(t::reference_dump_name("") == "frame");

    const t::TempDir tmp("reference-dump");
    const std::string stored = p::join(tmp.path(), "scene.d3d12.rgba");
    JAGE_CHECK(p::write_file(stored, kFrames));

    // 2. dump_reference creates a missing dump folder, writes drive-letter paths cleanly and suffixes collisions.
    const std::string auto_dump = p::join(tmp.path(), "auto-created-dump");
    const std::string win_path = "C:\\work\\engine\\renderer\\tests\\ref\\scene.d3d12.rgba";
    JAGE_CHECK(!p::exists(auto_dump));
    JAGE_CHECK(t::dump_reference(auto_dump, win_path, kFrames));
    JAGE_CHECK(t::dump_reference(auto_dump, win_path, kFrames));
    std::vector<std::uint8_t> d0, d1;
    JAGE_CHECK(p::read_file(p::join(auto_dump, backslashes), d0) && d0 == kFrames);
    JAGE_CHECK(p::read_file(p::join(auto_dump, backslashes + ".1"), d1) && d1 == kFrames);

    // 3. load_reference dumps through JAGE_REFERENCE_DUMP on a drive-letter path with sanitized filename and collision suffix.
    const std::string dump_dir = p::join(tmp.path(), "dump");
    const std::string fake_drive = "C:/work/engine/renderer/tests/ref/scene.d3d12.rgba";
    const std::string ext_ref = t::external_reference_path(fake_drive, tmp.path());
    JAGE_CHECK(p::create_directories(p::parent_path(ext_ref)) && p::write_file(ext_ref, kFrames));
    {
        const Env dump_env("JAGE_REFERENCE_DUMP", dump_dir.c_str());
        const Env ext_env("JAGE_EXTERNAL_REFERENCE_DIR", tmp.path().c_str());
        const Env write_env("JAGE_WRITE_REFERENCES", nullptr);
        const Env ci_env("CI", nullptr);
        std::vector<std::uint8_t> loaded, dumped, dumped1;
        JAGE_CHECK(t::load_reference(fake_drive, kFrames, loaded, true) && loaded == kFrames);
        loaded.clear();
        JAGE_CHECK(t::load_reference(fake_drive, kFrames, loaded, true) && loaded == kFrames);
        JAGE_CHECK(p::read_file(p::join(dump_dir, slashes), dumped) && dumped == kFrames);
        JAGE_CHECK(p::read_file(p::join(dump_dir, slashes + ".1"), dumped1) && dumped1 == kFrames);
    }

    // 4. A failed dump write returns false and emits one Warning on channel "test" naming the target path.
    const std::string blocker = p::join(tmp.path(), "not-a-dir");
    JAGE_CHECK(p::write_file(blocker, kFrames));
    struct Capture {
        int warnings = 0;
        std::string last_sub, last_msg;
    } cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev_sink = jage::core::diagnostic_sink(&prev_user);
    struct RestoreSink {
        jage::core::DiagnosticSink sink;
        void* user;
        ~RestoreSink() { jage::core::replace_diagnostic_sink(sink, user); }
    } restore{prev_sink, prev_user};
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<Capture*>(u);
        if (d.severity == jage::core::Severity::Warning) {
            ++c->warnings;
            c->last_sub = std::string(d.subsystem);
            c->last_msg = std::string(d.message);
        }
    }, &cap);
    {
        const Env dump_env("JAGE_REFERENCE_DUMP", blocker.c_str());
        const Env ext_env("JAGE_EXTERNAL_REFERENCE_DIR", nullptr);
        const Env write_env("JAGE_WRITE_REFERENCES", nullptr);
        const Env ci_env("CI", nullptr);
        std::vector<std::uint8_t> loaded;
        JAGE_CHECK(t::load_reference(stored, kFrames, loaded, false) && loaded == kFrames);
    }
    JAGE_CHECK(cap.warnings == 1 && cap.last_sub == "test" && cap.last_msg.find(blocker) != std::string::npos);
    JAGE_CHECK(!t::dump_reference(blocker, win_path, kFrames) && cap.warnings == 2 && cap.last_msg.find(backslashes) != std::string::npos);
}
