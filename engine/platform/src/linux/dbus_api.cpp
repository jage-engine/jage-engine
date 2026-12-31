#include "dbus_api.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::platform::dbus {
namespace {

template <typename Fn>
bool bind(const Library& library, const char* name, Fn& out) {
    out = reinterpret_cast<Fn>(library.symbol(name));
    return out != nullptr;
}

void load(Api& a) {
    std::string why;
    if (!a.library.open("libdbus-1.so.3", why)) {
        a.error = "libdbus-1 cannot be loaded (" + why + ")";
        return;
    }
    const char* missing = nullptr;
#define JAGE_DBUS_BIND(result, name, parameters) if (!bind(a.library, #name, a.name)) missing = #name;
    JAGE_DBUS_FUNCTIONS(JAGE_DBUS_BIND)
#undef JAGE_DBUS_BIND
    if (missing != nullptr) a.error = std::string("libdbus-1 lacks ") + missing;
}

}  // namespace

const Api& api() {
    static const Api* const a = [] {
        auto* made = new Api();  // never unloaded: a conversation on its own thread may outlast the program's end
        load(*made);
        return made;
    }();
    return *a;
}

std::string session_address() {
    std::string address, folder;
    if (get_env("DBUS_SESSION_BUS_ADDRESS", address) && !address.empty()) return address.starts_with("autolaunch:") ? std::string() : address;
    if (!get_env("XDG_RUNTIME_DIR", folder) || folder.empty()) folder = "/run/user/" + std::to_string(::getuid());
    const std::string socket = join(folder, "bus");
    struct stat s {};
    return ::stat(socket.c_str(), &s) == 0 && S_ISSOCK(s.st_mode) ? "unix:path=" + socket : std::string();
}

Connection* connect(const Api& bus, const std::string& address, std::string& why) {
    Error error{};
    bus.dbus_error_init(&error);
    Connection* c = bus.dbus_connection_open_private(address.c_str(), &error);
    if (c != nullptr) {
        bus.dbus_connection_set_exit_on_disconnect(c, 0);
        if (bus.dbus_bus_register(c, &error) == 0) {
            close(bus, c);
            c = nullptr;
        }
    }
    if (c == nullptr) why = std::string("the session bus refused: ") + (error.message != nullptr ? error.message : "no reason given");
    bus.dbus_error_free(&error);
    return c;
}

void close(const Api& bus, Connection* c) noexcept {
    if (c == nullptr) return;
    bus.dbus_connection_close(c);
    bus.dbus_connection_unref(c);
}

}  // namespace jage::platform::dbus
