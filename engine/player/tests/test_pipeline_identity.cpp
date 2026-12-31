#include <string>

#include "pipeline_identity.hpp"
#include "jage/test/test.hpp"

namespace detail = jage::player::detail;
namespace p = jage::platform;

JAGE_TEST(pipeline_identity, a_rebuild_changes_the_list_only_for_the_pack_whose_entries_changed) {
    namespace j = jage::core::json;
    const auto manifest = [](const char* main, const char* other, const char* gl) {
        const auto pack = [](const char* name, const char* hash) {
            return j::Value(j::Object{{"name", j::Value(name)}, {"table", j::Value(hash)}});
        };
        return j::Value(j::Object{{"packs", j::Value(j::Array{
            pack("materials", other), pack("shaders", "first"), pack("shaders", main), pack("gles", gl)})}});
    };
    const auto original = manifest("second", "old", "gl");
    const auto key = detail::shader_pack_key(original, "shaders");
    JAGE_CHECK(!key.empty() && detail::shader_pack_key(original, "unknown").empty());
    JAGE_CHECK(key != detail::shader_pack_key(manifest("changed", "old", "gl"), "shaders"));
    JAGE_CHECK(key == detail::shader_pack_key(manifest("second", "new", "gl-2"), "shaders"));
    JAGE_CHECK(detail::shader_pack_key(manifest("", "old", "gl"), "shaders").empty());
    JAGE_CHECK(detail::shader_pack_key(original, "gles") != detail::shader_pack_key(manifest("second", "old", "gl-2"), "gles"));
}

JAGE_TEST(pipeline_identity, shader_source_and_compiler_inputs_select_the_list_across_checkouts) {
    const jage::test::TempDir first("library-a"), second("library-b"), extra("library-extra");
    const auto fill = [](const std::string& root, const char* text) {
        return p::create_directories(p::join(root, "sub")) && p::write_text(p::join(root, "sub/main.slang"), text);
    };
    JAGE_CHECK(fill(first.path(), "a") && fill(second.path(), "a") && fill(extra.path(), "a"));
    const auto key = detail::shader_library_key(first.path(), "", "engine", "compiler");
    JAGE_CHECK(!key.empty() && key == detail::shader_library_key(second.path(), "", "engine", "compiler"));
    JAGE_CHECK(key != detail::shader_library_key(first.path(), "", "engine", "new"));
    JAGE_CHECK(key != detail::shader_library_key(first.path(), extra.path(), "engine", "compiler"));
    JAGE_CHECK(key != detail::shader_library_key(first.path(), "", "engine", "compiler", extra.path()) && detail::shader_library_key(first.path(), "", "engine", "compiler", p::join(first.path(), "missing")).empty());
    JAGE_CHECK(fill(second.path(), "b") && key != detail::shader_library_key(second.path(), "", "engine", "compiler"));
    JAGE_CHECK(detail::shader_library_key(p::join(first.path(), "missing"), "", "engine", "compiler").empty());
}
