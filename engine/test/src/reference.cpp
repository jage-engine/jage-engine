#include "jage/test/reference.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace jage::test {
namespace {

bool env_set(std::string_view name) {
    std::string value;
    return platform::get_env(name, value) && !value.empty() && value != "0";
}

}  // namespace

ReferencePolicy reference_policy() {
    std::string ext;
    (void)platform::get_env("JAGE_EXTERNAL_REFERENCE_DIR", ext);
    return ReferencePolicy{env_set("JAGE_WRITE_REFERENCES"), env_set("CI"), env_set("JAGE_EXACT_REFERENCES"), std::move(ext)};
}

std::string external_reference_path(std::string_view file, std::string_view external_root) {
    if (external_root.empty()) return std::string(file);
    const std::string norm_file = platform::normalize(file);
    const std::string norm_root = platform::normalize(external_root);
    if (norm_file == norm_root || norm_file.starts_with(norm_root + "/")) return norm_file;
    std::string_view rel;
    if (norm_file.starts_with("engine/")) {
        rel = norm_file;
    } else if (const std::size_t at = norm_file.rfind("/engine/"); at != std::string::npos) {
        rel = std::string_view(norm_file).substr(at + 1);
    } else {
        rel = platform::file_name(norm_file);
    }
    return platform::join(norm_root, rel);
}

bool gles_reference(std::string_view file) {
    const std::string_view name = platform::file_name(file);
    const std::string_view stem = name.substr(0, name.size() - platform::extension(name).size());
    return stem.ends_with(".gles");
}

std::string reference_actual_path(std::string_view file, std::string_view actual_dir) {
    const std::string_view name = platform::file_name(file);
    const std::string_view ext = platform::extension(name);
    return platform::join(actual_dir, std::string(name.substr(0, name.size() - ext.size())) + ".actual" + std::string(ext));
}

std::string reference_dump_name(std::string_view file) {
    if (file.empty()) return "frame";
    std::string name(file);
    for (char& c : name) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 32 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
    }
    return name;
}

bool dump_reference(std::string_view dump_dir, std::string_view file, std::span<const std::uint8_t> rendered) {
    const std::string name = reference_dump_name(file);
    std::string path = platform::join(dump_dir, name);
    for (int n = 1; platform::exists(path); ++n) path = platform::join(dump_dir, name + "." + std::to_string(n));
    if (!platform::create_directories(dump_dir) || !platform::write_file(path, rendered)) {
        core::emit(core::Severity::Warning, "test", "JAGE_REFERENCE_DUMP: cannot write " + path);
        return false;
    }
    return true;
}

ReferenceFetch fetch_reference(const ReferencePolicy& policy, std::string_view file, std::string_view actual_dir, std::span<const std::uint8_t> rendered,
                               std::vector<std::uint8_t>& reference, bool writable) {
    ReferenceFetch result;
    const std::string path(file);
    const bool has_ext = !policy.external_dir.empty();
    const std::string ext_path = has_ext ? external_reference_path(file, policy.external_dir) : std::string{};
    const std::string& write_target = has_ext ? ext_path : path;
    std::string leading;
    if (policy.write_switch && policy.ci) leading = "JAGE_WRITE_REFERENCES is ignored in CI: a checkout there is shared by every job of a runner. ";
    if (policy.writes() && !writable) leading = "the reference " + path + " is shared with another backend: JAGE_WRITE_REFERENCES leaves it. ";
    if (policy.writes() && writable) {
        if (rendered.empty()) {
            result.note = "nothing was rendered: the reference " + write_target + " is not written";
            return result;
        }
        const std::string_view dir = platform::parent_path(write_target);
        if ((!dir.empty() && !platform::create_directories(dir)) || !platform::write_file(write_target, rendered)) {
            result.note = "cannot write the reference " + write_target;
            return result;
        }
        result.outcome = ReferenceOutcome::Written;
        result.note = "wrote the reference " + write_target + " (JAGE_WRITE_REFERENCES)";
        return result;
    }
    if ((has_ext && platform::read_file(ext_path, reference)) || platform::read_file(file, reference)) {
        result.outcome = ReferenceOutcome::Loaded;
        result.note = leading;
        return result;
    }
    if (gles_reference(file)) {
        result.outcome = ReferenceOutcome::Skipped;
        result.note = leading + "skipped: the reference " + path + " does not exist (" + std::string(kNoGlesReason) + ")";
        return result;
    }
    const std::string& missing_target = has_ext && writable ? ext_path : path;
    const std::string actual = reference_actual_path(file, actual_dir);
    const bool kept = !rendered.empty() && platform::write_file(actual, rendered);
    result.note = leading + "the reference " + missing_target + " does not exist: " + (kept ? "this run's frames are in " + actual + "; " : std::string()) +
                  "make it with JAGE_WRITE_REFERENCES=1 on this backend (or take the frames from a CI run) and commit it (manual 15, \"Reference images\")";
    return result;
}

ReferenceLoad load_reference(std::string_view file, std::span<const std::uint8_t> rendered, std::vector<std::uint8_t>& reference, bool writable, std::source_location where) {
    // JAGE_REFERENCE_DUMP: every compared frame into that folder, so two runs (the renderer's cull stages) compare byte for byte
    if (std::string dump; platform::get_env("JAGE_REFERENCE_DUMP", dump) && !dump.empty()) (void)dump_reference(dump, file, rendered);
    const ReferencePolicy policy = reference_policy();
    const ReferenceFetch fetched = fetch_reference(policy, file, platform::executable_directory(), rendered, reference, writable);
    if (fetched.outcome == ReferenceOutcome::Missing) check(false, fetched.note, where);
    else if (!fetched.note.empty()) std::printf("    %s\n", fetched.note.c_str());
    if (fetched.outcome == ReferenceOutcome::Loaded && policy.exact) {
        std::size_t differ = std::max(rendered.size(), reference.size()) - std::min(rendered.size(), reference.size());
        for (std::size_t i = 0; i < std::min(rendered.size(), reference.size()); ++i) differ += rendered[i] != reference[i] ? 1 : 0;
        if (differ != 0) {
            const std::string ext_path = !policy.external_dir.empty() ? external_reference_path(file, policy.external_dir) : std::string{};
            const std::string shown = !ext_path.empty() && platform::exists(ext_path) ? ext_path : std::string(file);
            const std::string line = std::to_string(differ) + " of " + std::to_string(rendered.size()) + " bytes differ from the reference " + shown + " (JAGE_EXACT_REFERENCES)";
            std::printf("    %s\n", line.c_str());
            keep_actual(file, rendered);
            check(false, line, where);
        }
    }
    return ReferenceLoad{fetched.outcome};
}

ReferenceLoad read_reference(std::string_view file, std::vector<std::uint8_t>& reference, std::source_location where) {
    std::string ext_dir;
    (void)platform::get_env("JAGE_EXTERNAL_REFERENCE_DIR", ext_dir);
    const std::string ext_path = !ext_dir.empty() ? external_reference_path(file, ext_dir) : std::string{};
    if ((!ext_path.empty() && platform::read_file(ext_path, reference)) || platform::read_file(file, reference)) return ReferenceLoad{ReferenceOutcome::Loaded};
    if (gles_reference(file)) {
        std::printf("    skipped: the reference %s does not exist (%s)\n", std::string(file).c_str(), std::string(kNoGlesReason).c_str());
        return ReferenceLoad{ReferenceOutcome::Skipped};
    }
    std::printf("    the reference %s does not exist (manual 15, \"Reference images\")\n", std::string(file).c_str());
    check(false, "the reference " + std::string(file) + " exists", where);
    return ReferenceLoad{ReferenceOutcome::Missing};
}

void keep_actual(std::string_view reference_file, std::span<const std::uint8_t> rendered) {
    const std::string actual = reference_actual_path(reference_file, platform::executable_directory());
    if (platform::write_file(actual, rendered)) std::printf("    this run's frames are in %s\n", actual.c_str());
}

ReferenceDifference compare_with_reference(std::span<const std::uint8_t> rendered, std::span<const std::uint8_t> reference, int levels, ReferenceAdapter adapter) noexcept {
    ReferenceDifference d;
    if (rendered.size() != reference.size()) { d.bytes = std::max(rendered.size(), reference.size()); return d; }
    d.allowed = rendered.size() / 4 * kHardwarePixelsPerMillion / 1000000;
    for (std::size_t i = 0; i < rendered.size(); i += 4) {
        int worst = 0;
        for (std::size_t c = i; c < std::min(i + 4, rendered.size()); ++c) {
            const int e = std::abs(static_cast<int>(rendered[c]) - static_cast<int>(reference[c]));
            d.bytes += e > levels ? 1u : 0u;
            worst = std::max(worst, e);
        }
        d.pixels += worst > kHardwareLevels ? 1u : 0u;
        d.beyond += worst > kHardwareLimit ? 1u : 0u;
    }
    d.holds = adapter == ReferenceAdapter::Hardware ? d.pixels <= d.allowed && d.beyond == 0 : d.bytes == 0;
    return d;
}

}  // namespace jage::test
