#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Key material named on a command line but never held there: env:<VARIABLE> or file:<path>, and files of keys and tokens (manual 04, "Secrets on the command line").
namespace jage::platform {

inline constexpr std::uint64_t kMaxSecretBytes = 4096;

// What keeps a file from being a key file, the first a refusal names.
enum class KeyFileFault : std::uint8_t { None, Missing, Link, NotRegular, Owner, Names, Open };
struct KeyFileCheck {
    KeyFileFault fault = KeyFileFault::Missing;
    std::string owner, user;  // with Owner: the file's owner and the process user (POSIX uids, Windows SIDs)
};
// A regular file at the name itself with that one name, owned as is_owner_only says, that no one else reaches (manual 04, "Secrets on the
// command line": no group or other bit, no access list entry, on Windows no allow entry for anyone but owner, user, SYSTEM, Administrators).
[[nodiscard]] KeyFileCheck check_key_file(std::string_view path);
[[nodiscard]] bool is_key_file(std::string_view path);
// Checks and reads through one handle as is_key_file says, at most `max_bytes`.
[[nodiscard]] bool read_key_file(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out);
// A file of key material an option names: refused when missing, a link, no regular file, not a key file or over `max_bytes`, with an error
// that starts with `option` and names neither the path nor a byte of the file, since a shell may have put the secret where the path belongs.
[[nodiscard]] bool read_key_material(std::string_view option, std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, std::string& error);
// A key file's text: a UTF-8 byte order mark dropped, UTF-16 with its mark taken as the ASCII it holds; false for UTF-16 beyond ASCII.
[[nodiscard]] bool key_file_text(std::span<const std::uint8_t> bytes, std::string& text);

// Whether `source` has one of the two forms; a value given in its place has neither.
[[nodiscard]] bool is_secret_source(std::string_view source) noexcept;
// The secret `source` names, white space around it cut; refused for another form, an unset or empty variable, or a file read_key_material
// refuses or that is empty. `error` starts with `option` and holds neither the value nor the variable's name nor the path.
[[nodiscard]] bool read_secret(std::string_view option, std::string_view source, std::string& value, std::string& error);

// Zeroes memory a store the compiler cannot drop (memset_s, SecureZeroMemory, explicit_bzero or volatile stores).
void secure_zero(void* data, std::size_t size) noexcept;
void wipe(std::string& s) noexcept;
void wipe(std::vector<std::uint8_t>& v) noexcept;
// Zeroes a secret's bytes when the scope that holds it ends, on every path out of it.
class WipeOnExit {
public:
    explicit WipeOnExit(std::string& s) noexcept : string_(&s) {}
    explicit WipeOnExit(std::vector<std::uint8_t>& v) noexcept : bytes_(&v) {}
    WipeOnExit(void* data, std::size_t size) noexcept : raw_(data), size_(size) {}
    WipeOnExit(const WipeOnExit&) = delete;
    WipeOnExit& operator=(const WipeOnExit&) = delete;
    ~WipeOnExit();

private:
    std::string* string_ = nullptr;
    std::vector<std::uint8_t>* bytes_ = nullptr;
    void* raw_ = nullptr;
    std::size_t size_ = 0;
};

// The engine's variables that hold a secret, by name; JAGE_PACK_KEY_<NAME> is one too.
[[nodiscard]] std::span<const std::string_view> secret_variables() noexcept;
// One of those, whatever an env: source named here.
[[nodiscard]] bool is_engine_secret_variable(std::string_view name);
// A variable of the engine that holds a secret, or one an env: source named in this process.
[[nodiscard]] bool is_secret_variable(std::string_view name);
void note_secret_variable(std::string_view name);
// Whether a child started as `program` is this engine (jage or this very executable), which reads its secrets itself; every other child
// gets none of them in its environment unless its caller hands one on by name (manual 04).
[[nodiscard]] bool child_takes_secrets(std::string_view program);

// `text` for a reader outside this machine's user: the value of every environment variable whose name says it holds a secret, eight bytes or more and
// no path that exists, reads <NAME> (manual 04, "Secrets on the command line"); so does the value of every variable in `named`.
[[nodiscard]] std::string without_secrets(std::string text, std::span<const std::string> named = {});
// The variables a command line names for its secrets: [<name>=]env:<VARIABLE>, and the value of an option whose name ends with -env.
[[nodiscard]] std::vector<std::string> secret_variables_named(std::span<const std::string_view> args);

// An argument as an error may show it: --name=<value> for one with '=', since what follows may be a secret.
[[nodiscard]] std::string shown_argument(std::string_view argument);

}  // namespace jage::platform
