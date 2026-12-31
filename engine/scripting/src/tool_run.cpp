// run_tools: finds and runs [Tool] methods through Jage.Runtime's ToolRunner (manual chapter 22, "Tools").
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/host.hpp"

namespace jage::scripting {
namespace {

// each element ends in a NUL, so the runner keeps an empty last argument
void push(std::string& argument, std::string_view part) {
    argument += part;
    argument += '\0';
}

std::string text_of(const core::json::Value& o, std::string_view key) {
    const core::json::Value* v = o.find(key);
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
}

bool read_result(std::string_view file, ToolResult& out, std::string& error) {
    std::string text;
    core::json::Value v;
    core::json::ParseError perr;
    if (!platform::read_text(file, text) || !core::json::parse(text, v, perr) || v.type() != core::json::Type::Object) {
        error = "the tool runner left no result (Jage.Runtime without Jage.Hosting.ToolRunner?)";
        return false;
    }
    if (const core::json::Value* c = v.find("exit_code"); c != nullptr && c->is_number()) out.exit_code = static_cast<int>(c->as_int());
    out.error = text_of(v, "error");
    out.output = text_of(v, "output");
    if (const auto* bank = v.find("bank")) out.bank = core::json::write_line(*bank);
    if (const core::json::Value* tools = v.find("tools"); tools != nullptr && tools->type() == core::json::Type::Array)
        for (const core::json::Value& t : tools->as_array()) {
            const core::json::Value* a = t.find("arguments");
            out.tools.push_back(ToolInfo{text_of(t, "name"), text_of(t, "method"), text_of(t, "assembly"), text_of(t, "description"), a != nullptr && a->as_bool()});
        }
    if (const core::json::Value* problems = v.find("problems"); problems != nullptr && problems->type() == core::json::Type::Array)
        for (const core::json::Value& p : problems->as_array()) out.problems.push_back(p.as_string());
    return true;
}

}  // namespace

bool run_tools(const ToolRequest& request, ToolResult& result, std::string& error) {
    result = ToolResult{};
    std::string assembly = request.assembly;
    if (assembly.empty()) {
        if (request.project.empty()) {
            error = "no project folder and no game assembly to find tools in";
            return false;
        }
        if (!project_code_assembly(request.project, assembly, error)) return false;
        if (assembly.empty()) {
            // a project without C# has no tools
            if (request.name.empty()) {
                result.exit_code = 0;
                return true;
            }
            error = "the project has no C# code in source/ to find '" + request.name + "' in (--assembly names a compiled game)";
            return false;
        }
    }
    if (!platform::exists(assembly)) {
        error = "no game assembly at " + assembly;
        return false;
    }
    if (!clr_start(default_gc_profile(), error)) return false;
    const platform::ScopedTempDir folder("tool-result");
    const std::string file = folder.child("result.json");
    std::string argument;
    push(argument, "--assembly");
    push(argument, assembly);
    if (!request.project.empty()) {
        push(argument, "--project");
        push(argument, request.project);
    }
    push(argument, "--result");
    push(argument, file);
    if (!request.name.empty()) {
        push(argument, "--run");
        push(argument, request.name);
    }
    if (request.capture) push(argument, "--capture");
    push(argument, "--");
    for (const std::string& a : request.args) push(argument, a);
    std::int32_t code = 2;
    if (!clr_call(clr_status().runtime_assembly, "Jage.Hosting.ToolRunner, Jage.Runtime", "Run", argument, code, error)) {
        (void)platform::remove_file(file);
        return false;
    }
    const bool read = read_result(file, result, error);
    (void)platform::remove_file(file);
    if (!read) return false;
    result.exit_code = static_cast<int>(code);
    return true;
}

}  // namespace jage::scripting
