#include <atomic>
#include <string>
#include <vector>

#include "runtime.hpp"
#include "jage/core/command.hpp"
#include "jage/platform/file.hpp"
#include "state.hpp"

namespace jage::python {

namespace {

struct CliResult {
    int code = 0;
    std::string output;
};

std::atomic<std::uint64_t> g_capture_serial{0};

// Commands print with printf: capture the C runtime's stdout through a temporary file.
CliResult run_captured(const core::Command& c, const std::vector<std::string>& args) {
    std::vector<std::string_view> views(args.begin(), args.end());
    const std::string path = platform::join(platform::process_temp_directory(), "cli-" + std::to_string(g_capture_serial.fetch_add(1)) + ".txt");
    CliResult r;
    platform::StdoutCapture capture;
    if (!capture.begin(path)) {
        r.code = core::run_command(c, views);  // nowhere to capture: the output goes to the process's standard output
        return r;
    }
    r.code = core::run_command(c, views);
    (void)capture.end(r.output);
    return r;
}

}  // namespace

nb::object run_cli(std::string_view command, nb::args args) {
    enter_engine();
    const core::Command* c = core::find_command(command);
    if (c == nullptr) raise_value("jage: no CLI command " + std::string(command));
    std::vector<std::string> a;
    for (nb::handle h : args) a.push_back(nb::cast<std::string>(nb::str(h)));
    if (const std::vector<std::string_view> views(a.begin(), a.end()); core::starts_another_engine(command, views))
        raise_value("jage: engine exec puts another engine in this process's place and ends Python; start it with subprocess.run([\"jage\", \"engine\", \"exec\", ...])");
    nb::object out = nb::module_::import_("sys").attr("stdout");
    if (!out.is_none() && nb::hasattr(out, "flush")) out.attr("flush")();
    CliResult r = run_captured(*c, a);  // with the GIL held: no other Python thread prints into the redirected stdout
    (void)flush_diagnostics();
    return nb::cast(std::move(r));
}

void bind_cli(nb::module_& m) {
    using namespace nb::literals;
    nb::class_<CliResult>(m, "CliResult", "The exit code and the captured standard output of a CLI command run in the process.")
        .def_ro("code", &CliResult::code)
        .def_ro("output", &CliResult::output)
        .def_prop_ro("ok", [](const CliResult& r) { return r.code == 0; })
        .def("__repr__", [](const CliResult& r) { return "CliResult(code=" + std::to_string(r.code) + ", output=" + std::to_string(r.output.size()) + " bytes)"; });
    nb::module_ cli = nb::borrow<nb::module_>(m.attr("cli"));
    cli.def("run", [](std::string_view command, nb::args args) { return run_cli(command, args); }, "command"_a, "args"_a,
            "Runs `jage <command> args...` in the process (the same handler as the CLI and the MCP tool cli.<command>).");
}

}  // namespace jage::python
