#pragma once
// What the families of the signing component share: the tool runs with the error texts of manual 28 "Platform signatures", and the text helpers.
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "jage/build/codesign.hpp"

namespace jage::build::codesign::detail {

[[nodiscard]] bool on(std::string_view system) noexcept;
[[nodiscard]] bool apple_kind(Kind k) noexcept;
[[nodiscard]] bool android_kind(Kind k) noexcept;
[[nodiscard]] bool is_sha1(std::string_view s) noexcept;
[[nodiscard]] std::string upper_hex(std::string_view s);
[[nodiscard]] std::string trimmed(std::string_view s);
[[nodiscard]] std::vector<std::string_view> lines_of(std::string_view text);
// The lines are views into `text`, so a temporary string is refused: it would be gone before a line is read.
template <typename T>
    requires std::is_same_v<std::remove_const_t<T>, std::string>
std::vector<std::string_view> lines_of(T&&) = delete;
// The rest of the first line that starts with `key` after its leading blanks.
[[nodiscard]] std::string value_of(std::string_view text, std::string_view key);
// The value of the last line that starts with `key`: a tool writes the path it was given on an earlier line, so no path line can give it.
[[nodiscard]] std::string last_value_of(std::string_view text, std::string_view key);
// The values of the last unbroken run of lines that start with `key`, in their order.
[[nodiscard]] std::vector<std::string> last_run_of(std::string_view text, std::string_view key);
// False with `error` for a path holding a line break, which a tool's answer would carry onto a line of its own.
[[nodiscard]] bool one_line_path(std::string_view path, std::string& error);
// A path a tool takes as a file and never as an option.
[[nodiscard]] std::string operand(std::string_view path);

// The bytes a tool reads to sign or check `path`: the file's size, or every file below a folder, links not followed.
[[nodiscard]] std::uint64_t artefact_bytes(std::string_view path);
// start(), and an exit code other than 0 is "<tool> failed with exit code N:" and the last 2000 characters it wrote; never its arguments.
[[nodiscard]] bool run(std::string_view tool, std::string_view program, std::span<const std::string> args, ToolRun& run, std::string& error, int seconds = kToolSeconds,
                       Environment environment = {});

[[nodiscard]] bool sign_apple(const Request& q, Report& report, std::string& error);
[[nodiscard]] bool verify_apple(std::string_view path, Kind kind, Report& report, std::string& error);
[[nodiscard]] Verdict verify_requirement_apple(std::string_view path, Kind kind, std::string_view requirement, std::string& why);
[[nodiscard]] Verdict gatekeeper_apple(std::string_view path, std::string& why);
[[nodiscard]] bool notarize_apple(std::string_view container, std::string_view profile, std::string_view keychain, Report& report, std::string& error);
// Extracts notarytool's Error line (else last non-empty line), stripping NUL and control characters.
[[nodiscard]] std::string notary_error_detail(std::string_view output);
[[nodiscard]] bool apple_identities(Kind kind, std::vector<Report>& out, std::string& error);
[[nodiscard]] bool check_apple_identity(const Request& q, std::string& error);
[[nodiscard]] bool check_apple(const Request& q, std::string& error);

[[nodiscard]] bool sign_windows(const Request& q, Report& report, std::string& error);
[[nodiscard]] bool verify_windows(std::string_view path, std::span<const std::uint8_t> anchor, Report& report, std::string& error);
// verify_windows through WinVerifyTrust; a non-empty `anchor` (DER) is then its one trusted root instead of the system's: the tests' fixtures.
[[nodiscard]] bool verify_windows_image(std::string_view path, std::span<const std::uint8_t> anchor, Report& report, std::string& error);
[[nodiscard]] bool windows_identities(std::vector<Report>& out, std::string& error);
[[nodiscard]] bool check_windows_identity(const Request& q, std::string& error);

[[nodiscard]] bool sign_android(const Request& q, Report& report, std::string& error);
[[nodiscard]] bool check_android(const Request& q, std::string& error);
[[nodiscard]] bool check_android_identity(const Request& q, std::string& error);
[[nodiscard]] bool android_identities(std::vector<Report>& out, std::string& error);

}  // namespace jage::build::codesign::detail
