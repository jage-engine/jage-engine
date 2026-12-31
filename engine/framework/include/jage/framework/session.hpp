#pragma once
#include "jage/framework/menu_stack.hpp"
#include "jage/platform/file.hpp"

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::framework {

class PreviousSession {
public:
    ~PreviousSession();
    bool begin(std::string_view folder, std::string_view version, std::string_view previous_log);
    [[nodiscard]] bool unexpected() const { return unexpected_; }
    [[nodiscard]] bool pending() const { return pending_; }
    void handled() { pending_ = false; }
    [[nodiscard]] std::string_view version() const { return version_; }
    [[nodiscard]] std::int64_t start() const { return start_; }
    [[nodiscard]] std::string_view log() const { return log_; }
private:
    jage::platform::FileLock owner_;
    std::string marker_, version_, log_;
    std::int64_t start_ = 0;
    bool unexpected_ = false, pending_ = false;
};

struct BootOptions {
    PreviousSession* previous = nullptr;
    std::function<void(std::string_view, std::string_view)> narrate;
    std::function<bool()> language_chosen;
    std::function<void(std::string_view)> choose_language;
    std::function<void()> finished;
    std::function<void(std::string_view screen, std::string_view problem)> failed;  // a step's screen did not open and the sequence ends
};
bool run_boot(MenuStack& stack, std::vector<BootStep> steps, BootOptions options = {});
// System speech for the start screens, only when the project asks for narration.
void narrate_boot(BootOptions& options, bool narrate);

struct ControllerInput {
    std::uint32_t connected = 0;
    int used = -1;
    bool other = false;
};
[[nodiscard]] ControllerInput controller_input();

class ControllerWatch {
public:
    bool enabled = false, while_paused = false;
    float delay = 0;
    void update(MenuStack& stack, ControllerInput input, bool paused, float dt);
private:
    std::uint32_t connected_ = 0, active_ = 0;
    float remaining_ = -1;
    bool initialized_ = false;
    std::weak_ptr<bool> dismiss_;
};

}  // namespace jage::framework
JAGE_FP_STRICT_END
