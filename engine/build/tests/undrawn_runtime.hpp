// A Linux client built without its shaders for a test that proves something else, as jage_test_undrawn_client (manual 28, "Linux clients").
#pragma once
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace jage::build::testing {

// `runtime` as it is on macOS and Windows; on Linux a copy in `work` whose runtime.json says "graphics": "none", its other files linked
inline std::string undrawn_runtime(const std::string& runtime, const std::string& work) {
#if defined(__linux__)
    std::vector<std::string> folders{""};
    while (!folders.empty()) {
        const std::string rel = folders.back();
        folders.pop_back();
        const std::string from = rel.empty() ? runtime : platform::join(runtime, rel);
        const std::string to = rel.empty() ? work : platform::join(work, rel);
        JAGE_CHECK(platform::create_directories(to));
        std::vector<platform::FileInfo> entries;
        JAGE_CHECK(platform::list_directory(from, entries));
        for (const platform::FileInfo& e : entries) {
            const std::string child = rel.empty() ? e.name : platform::join(rel, e.name);
            if (e.directory && !e.link) folders.push_back(child);
            else if (child != "runtime.json" && !platform::create_symlink(platform::join(runtime, child), platform::join(work, child)))
                JAGE_CHECK(platform::copy_file(platform::join(runtime, child), platform::join(work, child)));
        }
    }
    std::string text;
    core::json::Value doc;
    core::json::ParseError pe;
    JAGE_CHECK(platform::read_text(platform::join(runtime, "runtime.json"), text) && core::json::parse(text, doc, pe) && doc.type() == core::json::Type::Object);
    if (doc.type() == core::json::Type::Object) doc.set("graphics", core::json::Value("none"));
    JAGE_CHECK(platform::write_text(platform::join(work, "runtime.json"), core::json::write(doc)));
    return work;
#else
    (void)work;
    return runtime;
#endif
}

}  // namespace jage::build::testing
