#include "process_stacks.hpp"

#include <algorithm>

#include "jage/platform/file.hpp"

namespace jage::platform {

std::string stood_child_stacks(std::string_view name) { return join(join(engine_data_directory(), "stacks"), std::string(name) + ".txt"); }

namespace {
detail::ChildDeadline& deadline() {
    static detail::ChildDeadline d;
    return d;
}
}  // namespace

void set_child_deadline(std::int64_t at_ns, std::string_view stacks_file, void (*ended)(std::string_view command, const ProcessResult& result)) {
    deadline() = {at_ns, std::string(stacks_file), ended};
}

namespace detail {

const ChildDeadline& child_deadline() noexcept { return deadline(); }

void tell_child_deadline(std::string_view program, std::span<const std::string_view> args, const ProcessResult& out) {
    if (!out.timed_out || deadline().ended == nullptr) return;
    std::string command(program);
    for (const std::string_view a : args) (command += ' ') += a;
    deadline().ended(command, out);
}

std::string stacks_text(std::uint32_t pid, const ProcessStacks& stacks) {
    std::string out = "jage-stacks 1\nprocess " + std::to_string(pid) + "\n";
    if (!stacks.threads.empty()) out += "threads " + std::to_string(stacks.threads.size()) + "\n";
    if (!stacks.error.empty()) out += "missing " + stacks.error + "\n";
    if (!stacks.text.empty()) out += "\n" + stacks.text;
    // threads that stand at the same place share one stack: the idle workers of a pool are many
    std::vector<bool> told(stacks.threads.size(), false);
    for (std::size_t i = 0; i < stacks.threads.size(); ++i) {
        if (told[i]) continue;
        out += '\n';
        const std::vector<std::string>& frames = stacks.threads[i].frames;
        for (std::size_t k = i; k < stacks.threads.size(); ++k) {
            const ThreadStack& t = stacks.threads[k];
            if (told[k] || (k != i && (frames.empty() || t.frames != frames))) continue;
            told[k] = true;
            out += "thread " + std::to_string(t.id) + " " + (t.name.empty() ? std::string("-") : t.name) + (t.state.empty() ? "" : "  " + t.state) + "\n";
        }
        for (const std::string& f : frames) out += "    " + f + "\n";
    }
    if (out.size() > kStacksTextBytes) {
        out.resize(kStacksTextBytes);
        out += "\ncut after " + std::to_string(kStacksTextBytes) + " bytes\n";
    }
    return out;
}

void keep_stacks(std::uint32_t pid, std::intptr_t handle, const ProcessWatch& watch, ProcessResult& out) {
    if (watch.stacks_file.empty()) return;
    if (!create_directories(parent_path(watch.stacks_file))) { out.stacks_error = "the folder of " + watch.stacks_file + " cannot be made"; return; }
    const ProcessStacks stacks = read_process_stacks(pid, handle, watch.stacks_file);
    out.stacks_error = stacks.error;
    out.stacks_dump = stacks.dump;
    if (stacks.threads.empty() && stacks.text.empty()) return;
    if (write_text(watch.stacks_file, stacks_text(pid, stacks))) out.stacks_file = watch.stacks_file;
    else if (out.stacks_error.empty()) out.stacks_error = watch.stacks_file + " cannot be written";
}

}  // namespace detail
}  // namespace jage::platform
