#include "android_data.hpp"
#include "jage/persist/kv.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;

int android_data_child(int argc, char** argv) {
    if (argc != 5) return 2;
    p::android::set_files_directory_override(argv[2]);
    p::set_application_name(argv[3]);
    const std::string path = p::persistent_data_path();
    if (path.empty()) return 3;
    jage::persist::KvStore store;
    std::string error, stars, setting;
    if (!store.open(p::join(path, "settings"), error)) return 4;
    if (std::string_view(argv[4]) == "write")
        return store.put("stars", "42", error) && store.put("language", "de", error) ? 0 : 5;
    return store.get("stars", stars) && stars == "42" && store.get("language", setting) && setting == "de" ? 0 : 6;
}

JAGE_TEST(kv, android_persistent_data_path_keeps_keys_across_product_renames) {
    const jage::test::TempDir files("android-kv-path");
    const std::string before = p::application_name();
    p::android::set_files_directory_override(files.path());
    std::string error, stars;
    p::set_application_name("jage-kv-old-product");
    const std::string path = p::persistent_data_path();
    JAGE_CHECK(p::canonical_path(path) == p::canonical_path(files.child("jage-persistent")));
    {
        jage::persist::KvStore store;
        JAGE_CHECK(store.open(p::join(path, "settings"), error) && store.put("stars", "42", error));
    }
    p::set_application_name("jage-kv-new-product");
    {
        jage::persist::KvStore store;
        JAGE_CHECK(store.open(p::join(p::persistent_data_path(), "settings"), error) && store.get("stars", stars) && stars == "42");
    }
    p::android::set_files_directory_override({});
    p::set_application_name(before);
}

JAGE_TEST(kv, android_product_rename_and_process_restart_keep_keys) {
    const jage::test::TempDir files("android-kv");
    p::ProcessResult result;
    const std::string_view write[] = {"android-data", files.path(), "Old Product", "write"};
    JAGE_CHECK(jage::test::run_process(p::executable_path(), write, result));
    const std::string_view read[] = {"android-data", files.path(), "New Product", "read"};
    JAGE_CHECK(jage::test::run_process(p::executable_path(), read, result));
}

JAGE_TEST(kv, android_legacy_store_migrates_on_a_renamed_first_start) {
    const jage::test::TempDir files("android-legacy-kv");
    JAGE_CHECK(p::create_directories(files.child("jage/installs")));
    JAGE_CHECK(p::write_text(files.child("jage/installs/release"), "verified"));
    const std::string old = files.child("Old Product");
    {
        jage::persist::KvStore store;
        std::string error;
        JAGE_CHECK(store.open(p::join(old, "settings"), error));
        JAGE_CHECK(store.put("stars", "42", error));
        JAGE_CHECK(store.put("language", "de", error));
    }
    JAGE_CHECK(p::write_text(p::join(old, "player.log"), "previous run"));
    p::ProcessResult result;
    const std::string_view read[] = {"android-data", files.path(), "New Product", "read"};
    JAGE_CHECK(jage::test::run_process(p::executable_path(), read, result));
    JAGE_CHECK(!p::exists(old));
    std::string release;
    JAGE_CHECK(p::read_text(files.child("jage/installs/release"), release) && release == "verified");
    const std::string_view restart[] = {"android-data", files.path(), "Third Product", "read"};
    JAGE_CHECK(jage::test::run_process(p::executable_path(), restart, result));
}
