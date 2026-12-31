// Unit tests for Steam application id enforcement and SteamAPI_Init refusal (manual 28, "Steam app id").
#include <map>
#include <string>

#include "steam_gate.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace {

namespace p = jage::platform;
namespace d = jage::player::detail;

d::SteamGateInput make_env_input(std::uint32_t app_id, bool dev, std::map<std::string, std::string> env) {
    d::SteamGateInput in;
    in.configured_app_id = app_id;
    in.development = dev;
    in.platform = "macos";
    in.get_env = [e = std::move(env)](std::string_view name, std::string& out) -> bool {
        const auto it = e.find(std::string(name));
        if (it == e.end()) return false;
        out = it->second;
        return true;
    };
    return in;
}

}  // namespace

JAGE_TEST(steam_gate, release_refuses_spacewar_480_and_mismatched_app_ids) {
    std::string error;
    // unset configured app id enforces nothing
    JAGE_CHECK(d::check_steam_app_id_environment(make_env_input(0, false, {{"SteamAppId", "480"}}), error));
    // server build enforces nothing
    auto srv = make_env_input(446170, false, {{"SteamAppId", "480"}});
    srv.server = true;
    JAGE_CHECK(d::check_steam_app_id_environment(srv, error));
    // non-desktop platforms (android, ios) enforce nothing
    for (const char* plat : {"android", "ios"}) {
        auto mob = make_env_input(446170, false, {{"SteamAppId", "480"}});
        mob.platform = plat;
        JAGE_CHECK(d::check_steam_app_id_environment(mob, error));
    }
    // release refuses SteamAppId=480
    error.clear();
    JAGE_CHECK(!d::check_steam_app_id_environment(make_env_input(446170, false, {{"SteamAppId", "480"}}), error));
    JAGE_CHECK(error.find("SteamAppId=480") != std::string::npos && error.find("446170") != std::string::npos);
    // release refuses SteamGameId=480
    error.clear();
    JAGE_CHECK(!d::check_steam_app_id_environment(make_env_input(446170, false, {{"SteamGameId", " 480\n"}}), error));
    JAGE_CHECK(error.find("SteamGameId=480") != std::string::npos);
    // release refuses mismatched SteamAppId
    error.clear();
    JAGE_CHECK(!d::check_steam_app_id_environment(make_env_input(446170, false, {{"SteamAppId", "999"}}), error));
    JAGE_CHECK(error.find("SteamAppId=999") != std::string::npos && error.find("446170") != std::string::npos);
    // release refuses configured 480
    error.clear();
    JAGE_CHECK(!d::check_steam_app_id_environment(make_env_input(480, false, {}), error));
    JAGE_CHECK(error.find("480") != std::string::npos);
    // release accepts matching SteamAppId and empty SteamAppId at the env step
    JAGE_CHECK(d::check_steam_app_id_environment(make_env_input(446170, false, {{"SteamAppId", "446170"}}), error));
    JAGE_CHECK(d::check_steam_app_id_environment(make_env_input(446170, false, {}), error));
    // development build allows 480
    JAGE_CHECK(d::check_steam_app_id_environment(make_env_input(446170, true, {{"SteamAppId", "480"}}), error));
    JAGE_CHECK(d::check_steam_app_id_environment(make_env_input(480, true, {{"SteamAppId", "480"}}), error));

    // steam_appid.txt beside executable or in working directory
    const jage::test::TempDir tmp("steam-gate-txt");
    const std::string appid_file = p::join(tmp.path(), "steam_appid.txt");
    JAGE_CHECK(p::write_text(appid_file, "480\n"));
    auto with_txt = make_env_input(446170, false, {});
    with_txt.working_dir = tmp.path();
    error.clear();
    JAGE_CHECK(!d::check_steam_app_id_environment(with_txt, error));
    JAGE_CHECK(error.find("steam_appid.txt") != std::string::npos && error.find("SteamAppId=480") != std::string::npos);
    JAGE_CHECK(p::write_text(appid_file, "446170\n"));
    JAGE_CHECK(d::check_steam_app_id_environment(with_txt, error));
}

JAGE_TEST(steam_gate, the_steam_library_is_known_by_its_file_name_on_every_desktop) {
    namespace b = jage::build;
    for (const char* yes : {"libsteam_api.dylib", "steam_api64.dll", "steam_api.dll", "libsteam_api.so", "libsteam_api.so.1", "STEAM_API64.DLL", "../MacOS/libsteam_api.dylib", "native\\win-x64\\steam_api64.dll"})
        JAGE_CHECK(b::is_steam_api_library(yes));
    for (const char* no : {"", "steam_api", "libsteam_api.dylib.bak", "steam_api64.dll.sig", "libsteam_api.some", "mysteam_api.dll", "steam_api_extra.dll", "steamclient64.dll", "libsdkencryptedappticket.so"})
        JAGE_CHECK(!b::is_steam_api_library(no));
}

JAGE_TEST(steam_gate, client_init_exits_when_steam_absent_and_verifies_live_app_id) {
    std::string error;
    d::SteamGateSession session;
    // missing steam_api native library
    d::SteamGateInput missing;
    missing.configured_app_id = 446170;
    missing.platform = "windows";
    JAGE_CHECK(!d::check_steam_client_init(missing, session, error));
    JAGE_CHECK(error.find("Steam is absent") != std::string::npos && error.find("446170") != std::string::npos);

    // non-desktop platforms (android, ios) skip Steam client init
    for (const char* plat : {"android", "ios"}) {
        d::SteamGateInput mob = missing;
        mob.platform = plat;
        JAGE_CHECK(d::check_steam_client_init(mob, session, error) && !session.active());
    }

    // shader census offscreen skips live Steam init so headless builds pass on CI
    d::SteamGateInput census = missing;
    census.shader_census = true;
    census.window = false;
    JAGE_CHECK(d::check_steam_client_init(census, session, error));

#if defined(JAGE_TEST_STEAM_STUB_FILE)
    const std::string stub_path = JAGE_TEST_STEAM_STUB_FILE;
    const std::string stub_name(p::file_name(stub_path));
    d::SteamGateInput with_stub;
    with_stub.configured_app_id = 446170;
    with_stub.platform = "linux";
    with_stub.native_libraries = {{stub_name, stub_path}};

    // absent Steam: stub returns NoSteamClient (2)
    (void)p::set_env("JAGE_TEST_STEAM_STUB_MODE", "");
    error.clear();
    JAGE_CHECK(!d::check_steam_client_init(with_stub, session, error));
    JAGE_CHECK(error.find("Steam is absent") != std::string::npos && error.find("SteamAPI_Init failed") != std::string::npos && error.find("NoSteamClient") != std::string::npos);

    // live GetAppID()==480 refused in release
    (void)p::set_env("JAGE_TEST_STEAM_STUB_MODE", "ok:480");
    error.clear();
    JAGE_CHECK(!d::check_steam_client_init(with_stub, session, error));
    JAGE_CHECK(error.find("SteamAppId=480") != std::string::npos && !session.active());

    // live GetAppID()==0 refused in release (fails closed when Steam app id cannot be read)
    (void)p::set_env("JAGE_TEST_STEAM_STUB_MODE", "ok:0");
    error.clear();
    JAGE_CHECK(!d::check_steam_client_init(with_stub, session, error));
    JAGE_CHECK(error.find("cannot be read") != std::string::npos && error.find("446170") != std::string::npos && !session.active());

    // live GetAppID()==999 refused in release
    (void)p::set_env("JAGE_TEST_STEAM_STUB_MODE", "ok:999");
    error.clear();
    JAGE_CHECK(!d::check_steam_client_init(with_stub, session, error));
    JAGE_CHECK(error.find("999") != std::string::npos && error.find("446170") != std::string::npos && !session.active());

    // matching live GetAppID()==446170 succeeds and adopts session
    (void)p::set_env("JAGE_TEST_STEAM_STUB_MODE", "ok:446170");
    error.clear();
    JAGE_CHECK(d::check_steam_client_init(with_stub, session, error) && session.active());
    session.shutdown();
    JAGE_CHECK(!session.active() && !session.handed_over);

    // started outside Steam: a release build hands over without an error, a development build goes on to the init
    (void)p::set_env("JAGE_TEST_STEAM_STUB_MODE", "outside");
    error.clear();
    JAGE_CHECK(!d::check_steam_client_init(with_stub, session, error) && session.handed_over && error.empty() && !session.active());
    d::SteamGateSession development_session;
    with_stub.development = true;
    JAGE_CHECK(!d::check_steam_client_init(with_stub, development_session, error) && !development_session.handed_over && !error.empty());
    (void)p::set_env("JAGE_TEST_STEAM_STUB_MODE", "");
#endif
}
