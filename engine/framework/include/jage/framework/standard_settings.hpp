#pragma once
#include "jage/framework/settings.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/window.hpp"

namespace jage::audio { class Engine; }
namespace jage::renderer { class QualitySettings; }
namespace jage::text { class LocalizationManager; }

JAGE_FP_STRICT_BEGIN
namespace jage::framework {

struct DisplayChoice {
    jage::platform::WindowMode mode = jage::platform::WindowMode::Windowed;
    std::uint32_t width = 0, height = 0;
    bool operator==(const DisplayChoice&) const = default;
};

struct StandardOptions {
    std::string project, product;
    jage::platform::PlatformId platform = jage::platform::adapter().platform;
    bool offline = false, editor = false, opened = false;
    jage::platform::WindowId window = 0;
    std::uint32_t width = 1280, height = 720;
    jage::audio::Engine* mixer = nullptr;
    jage::text::LocalizationManager* languages = nullptr;
    jage::renderer::QualitySettings* quality = nullptr;
    std::function<double()> refresh;
    std::function<void(DisplayChoice)> display;
};

struct Controls {
    double sensitivity = 1;
    bool invert_y = false, vibration = true, reduce_vibration = false;
    [[nodiscard]] float rumble_gain() const { return !vibration ? 0.0f : reduce_vibration ? 0.5f : 1.0f; }
    [[nodiscard]] double look(double delta, bool vertical) const {
        return delta * sensitivity * (vertical && invert_y ? -1 : 1);
    }
};

class StandardSettings {
public:
    explicit StandardSettings(StandardOptions options);
    ~StandardSettings();
    StandardSettings(const StandardSettings&) = delete;
    StandardSettings& operator=(const StandardSettings&) = delete;
    bool install(Settings& registry, std::string_view json, std::string& error);
    bool open_window(std::string_view json, std::string& error);
    void frame(Settings& registry, double seconds);
    void refresh_rate();
    [[nodiscard]] const Controls& controls() const { return controls_; }
    [[nodiscard]] DisplayChoice display() const { return current_; }
    [[nodiscard]] bool reduced_motion() const { return reduced_; }
    [[nodiscard]] bool confirm_display() const { return !options_.offline; }
    void present(const Settings& registry, bool startup);
    void apply_audio(const Settings& registry);
    bool write_quality(const Setting& setting, const SettingValue& value, bool picked, std::string& error);  // not picked: back to the default
    void sync_quality(Settings& registry);

private:
    StandardOptions options_;
    Controls controls_;
    bool mono_ = false, reduced_ = false, follows_display_ = false;
    double elapsed_ = 0;
    std::uint64_t quality_generation_ = 0, quality_request_ = 0, quality_advice_ = 0;
    int preview_sync_ = 1;
    int baseline_rate_ = -1, baseline_sync_ = 1;
    DisplayChoice current_;
    std::unique_ptr<jage::renderer::QualitySettings> local_quality_;
    std::unique_ptr<jage::text::LocalizationManager> local_languages_;
    jage::core::json::Value overrides_, project_settings_;
    std::vector<std::string> buses_;
    bool add(Settings& registry, SettingDesc desc, std::string& error);
    bool add_accessibility(Settings& registry, const jage::core::json::Value& config, std::string& error);
    bool add_display(Settings& registry, std::string& error);
    bool add_quality(Settings& registry, const jage::core::json::Value& config, std::string& error);
    bool configure(std::string_view json, jage::core::json::Value& config, std::string& error);
    [[nodiscard]] int hz() const;
};

}  // namespace jage::framework
JAGE_FP_STRICT_END
