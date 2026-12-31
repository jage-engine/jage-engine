#pragma once
// libdbus-1 as the portal's chooser uses it: declared from the library's public reference, loaded at run time, never linked.
#include <cstdint>
#include <string>

#include "jage/platform/library.hpp"

namespace jage::platform::dbus {

struct Connection;
struct Message;
// DBusMessageIter is a caller's opaque buffer of 72 bytes on a 64-bit system; this one has room to spare
struct alignas(16) Iter {
    unsigned char bytes[256];
};
struct Error {
    const char* name;
    const char* message;
    unsigned bits;
    void* padding;
};
using Bool = std::uint32_t;

// the type codes and message types of the D-Bus specification
constexpr int kInvalid = 0, kByte = 'y', kBoolean = 'b', kUint32 = 'u', kString = 's', kObjectPath = 'o', kArray = 'a', kVariant = 'v', kStruct = 'r', kDictEntry = 'e';
constexpr int kMethodCall = 1, kMethodReturn = 2, kErrorReply = 3, kSignal = 4;

#define JAGE_DBUS_FUNCTIONS(X)                                                          \
    X(void, dbus_error_init, (Error*))                                                  \
    X(void, dbus_error_free, (Error*))                                                  \
    X(Connection*, dbus_connection_open_private, (const char*, Error*))                 \
    X(void, dbus_connection_close, (Connection*))                                       \
    X(void, dbus_connection_unref, (Connection*))                                       \
    X(void, dbus_connection_set_exit_on_disconnect, (Connection*, Bool))                \
    X(Bool, dbus_connection_get_is_connected, (Connection*))                            \
    X(Bool, dbus_connection_send, (Connection*, Message*, std::uint32_t*))              \
    X(void, dbus_connection_flush, (Connection*))                                       \
    X(Bool, dbus_connection_read_write, (Connection*, int))                             \
    X(Message*, dbus_connection_pop_message, (Connection*))                             \
    X(Bool, dbus_bus_register, (Connection*, Error*))                                   \
    X(const char*, dbus_bus_get_unique_name, (Connection*))                             \
    X(void, dbus_bus_add_match, (Connection*, const char*, Error*))                     \
    X(int, dbus_bus_request_name, (Connection*, const char*, unsigned, Error*))         \
    X(Message*, dbus_message_new_method_call, (const char*, const char*, const char*, const char*)) \
    X(Message*, dbus_message_new_method_return, (Message*))                             \
    X(Message*, dbus_message_new_signal, (const char*, const char*, const char*))       \
    X(Bool, dbus_message_set_destination, (Message*, const char*))                      \
    X(void, dbus_message_unref, (Message*))                                             \
    X(int, dbus_message_get_type, (Message*))                                           \
    X(std::uint32_t, dbus_message_get_reply_serial, (Message*))                         \
    X(const char*, dbus_message_get_path, (Message*))                                   \
    X(const char*, dbus_message_get_sender, (Message*))                                 \
    X(const char*, dbus_message_get_error_name, (Message*))                             \
    X(Bool, dbus_message_is_signal, (Message*, const char*, const char*))               \
    X(Bool, dbus_message_is_method_call, (Message*, const char*, const char*))          \
    X(Bool, dbus_message_iter_init, (Message*, Iter*))                                  \
    X(void, dbus_message_iter_init_append, (Message*, Iter*))                           \
    X(int, dbus_message_iter_get_arg_type, (Iter*))                                     \
    X(void, dbus_message_iter_get_basic, (Iter*, void*))                                \
    X(void, dbus_message_iter_recurse, (Iter*, Iter*))                                  \
    X(Bool, dbus_message_iter_next, (Iter*))                                            \
    X(Bool, dbus_message_iter_append_basic, (Iter*, int, const void*))                  \
    X(Bool, dbus_message_iter_append_fixed_array, (Iter*, int, const void*, int))       \
    X(Bool, dbus_message_iter_open_container, (Iter*, int, const char*, Iter*))         \
    X(Bool, dbus_message_iter_close_container, (Iter*, Iter*))

struct Api {
#define JAGE_DBUS_MEMBER(result, name, parameters) result (*name) parameters = nullptr;
    JAGE_DBUS_FUNCTIONS(JAGE_DBUS_MEMBER)
#undef JAGE_DBUS_MEMBER
    Library library;
    std::string error;  // why it cannot be used; empty when it can
};

// Loaded on the first call and kept; with a non-empty `error` no function may be called.
[[nodiscard]] const Api& api();

// The session bus's address: DBUS_SESSION_BUS_ADDRESS, else the bus of the user's runtime folder; empty when there is none. No bus is ever started.
[[nodiscard]] std::string session_address();

// A connection of its own to that bus, registered with it; null with the reason in `why`. close() ends it.
[[nodiscard]] Connection* connect(const Api& bus, const std::string& address, std::string& why);
void close(const Api& bus, Connection* c) noexcept;

}  // namespace jage::platform::dbus
