#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::framework {

inline constexpr std::string_view settings_path = "settings/settings.json";
enum class SettingKind { Bool, Choice, Range, Binding, Text };
enum class Apply { Live, OnConfirm, AtRestart };
using SettingValue = std::variant<bool, std::int64_t, double, std::string>;
using SettingTexts = std::map<std::string, std::string, std::less<>>;

struct SettingChoice {
    std::string value, term;
};

struct SettingDesc {
    std::string key, group = "game", label, hint;
    int order = 0;
    SettingKind kind = SettingKind::Bool;
    Apply apply = Apply::Live;
    SettingValue initial = false;
    std::map<std::string, SettingValue, std::less<>> defaults;
    std::vector<std::string> platforms, profiles, capabilities;
    std::vector<SettingChoice> choices;
    SettingTexts descriptions, colors;
    double min = 0, max = 1, step = 1;
    std::string unit, map, action, device;
    int slot = 0, max_length = 0;  // Text: the most characters its field takes, 0 for no limit
    bool affects_simulation = false, hidden = false;
    std::function<void(const SettingValue&)> on_apply;
    std::string quality_key;
    std::function<bool()> enabled;
    std::function<void()> restore;
    std::function<std::string(std::string_view)> adapt_saved;
};

extern jage::core::Registry<const SettingDesc*> setting_registry;
#define JAGE_SETTING(desc) JAGE_REGISTER(::jage::framework::setting_registry, &(desc))

class StandardSettings;

struct Setting {
    SettingDesc desc;
    std::string source;
    SettingValue value, applied;
    bool visible = false, dirty = false, chosen = false;
};

[[nodiscard]] std::string settings_profile();
bool settings_product(std::string_view project, std::string& product, std::string& error);
[[nodiscard]] std::string setting_text(const SettingDesc& desc, const SettingValue& value);
[[nodiscard]] jage::core::json::Value describe(const Setting& setting);

class Settings;
void set_settings_session(Settings* (*current)());

class Settings {
public:
    using Listener = std::function<void(std::string_view)>;
    explicit Settings(std::string profile = settings_profile(), std::string product = {});
    bool add(SettingDesc desc, std::string source, std::string& error);
    bool declare(std::string_view json, std::string_view source, std::string& error);
    bool install(std::string_view json, std::string& error, StandardSettings* standard = nullptr);
    [[nodiscard]] StandardSettings* standard() const { return standard_; }
    [[nodiscard]] bool handheld() const { return profile_ == "handheld" || profile_ == "console"; }
    [[nodiscard]] int display_seconds() const;
    bool keep_display();
    void frame(double seconds);
    void load(const SettingTexts* replay = nullptr);
    bool save();

    [[nodiscard]] const Setting* find(std::string_view key) const;
    [[nodiscard]] const SettingValue* get(std::string_view key) const;
    [[nodiscard]] std::vector<const Setting*> rows(bool include_hidden = false) const;
    [[nodiscard]] bool visible(std::string_view key) const;
    [[nodiscard]] bool pending() const;
    [[nodiscard]] const SettingTexts& simulation_values() const { return simulation_; }
    void restore_simulation(const SettingTexts* replay);
    bool set(std::string_view key, std::string_view value, std::string& error);
    bool set_value(std::string_view key, SettingValue value, std::string& error);
    bool reset_value(std::string_view key, std::string& error);
    bool apply(std::string_view key = {});
    void revert();
    void reset(std::string_view key_or_group = {});
    void on_changed(std::string key_or_group, Listener listener);
    void on_applied(Listener listener);
    void on_default(Listener listener);  // a row's default changed while the game runs

private:
    friend class StandardSettings;
    StandardSettings* standard_ = nullptr;
    std::map<std::string, SettingValue> previous_;
    double remaining_ = 0;
    void undo_display();
    std::string profile_, product_;
    std::map<std::string, Setting, std::less<>> entries_;
    std::vector<std::pair<std::string, Listener>> listeners_;
    Listener applied_, defaulted_;
    SettingTexts simulation_;
    std::optional<SettingTexts> replay_;
    std::map<std::string, Setting, std::less<>> saved_;
    bool loaded_ = false;
    void read(Setting& row, bool report = true);
    bool write_preferences();
    bool assign(std::string_view key, std::optional<SettingValue> value, std::string& error);
    void change(Setting& row, SettingValue value);
    void notify(const SettingDesc& desc);
    void commit(Setting& row);
    [[nodiscard]] bool replayed(const Setting& row) const;
};

}  // namespace jage::framework

JAGE_FP_STRICT_END
