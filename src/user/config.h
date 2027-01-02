#pragma once

#include <locale/locale.h>

class IConfigDef
{
public:
    virtual ~IConfigDef() = default;
    virtual bool IsHidden() = 0;
    virtual void SetHidden(bool hidden) = 0;
    virtual void ReadValue(toml::v3::ex::parse_result& toml) = 0;
    virtual void MakeDefault() = 0;
    virtual std::string_view GetSection() const = 0;
    virtual std::string_view GetName() const = 0;
    virtual std::string GetNameLocalised(ELanguage language) const = 0;
    virtual std::string GetDescription(ELanguage language) const = 0;
    virtual bool IsDefaultValue() const = 0;
    virtual const void* GetValue() const = 0;
    virtual std::string GetValueLocalised(ELanguage language) const = 0;
    virtual std::string GetValueDescription(ELanguage language) const = 0;
    // shared: the value for all games instead of the one in effect (IsGameOnly).
    virtual std::string GetDefinition(bool withSection = false, bool shared = false) const = 0;
    virtual std::string ToString(bool strWithQuotes = true, bool shared = false) const = 0;
    virtual void GetLocaleStrings(std::vector<std::string_view>& localeStrings) const = 0;
    virtual void SnapToNearestAccessibleValue(bool searchUp) = 0;
    virtual bool RequiresRestart() = 0;
    virtual void UpdateStore() = 0;
    virtual bool IsValueChanged() = 0;
    // A value for the game being played only (Config::SetGame). Turned on, it starts as a copy of the
    // shared value; turned off, the shared value is in effect again.
    virtual bool IsGameOnly() const = 0;
    virtual void SetGameOnly(bool gameOnly) = 0;
    // Takes the value, for this game only, if the game's own file has it.
    virtual void ReadGameValue(toml::v3::ex::parse_result& toml) = 0;
};

#define CONFIG_LOCALE            std::unordered_map<ELanguage, std::tuple<std::string, std::string>>
#define CONFIG_ENUM_LOCALE(type) std::unordered_map<ELanguage, std::unordered_map<type, std::tuple<std::string, std::string>>>

#define CONFIG_CALLBACK(name)       if (name.Callback) name.Callback(&name)
#define CONFIG_LOCK_CALLBACK(name)  if (name.LockCallback) name.LockCallback(&name)
#define CONFIG_APPLY_CALLBACK(name) if (name.ApplyCallback) name.ApplyCallback(&name)

#define WINDOWPOS_CENTRED        0x2FFF0000

extern std::vector<IConfigDef*> g_configDefinitions;

enum class EChannelConfiguration : uint32_t
{
    Stereo,
    Surround
};

enum class EGraphicsAPI : uint32_t
{
    Auto,
    Vulkan
};

enum class EWindowState : uint32_t
{
    Normal,
    Maximised
};

// Presentation of the game's 16:9 image. Fit keeps its proportions (black bars when the window's
// shape differs); Stretch fills the window. Old configs' "Auto"/"Original" read as the default.
enum class EAspectRatio : uint32_t
{
    Fit,
    Stretch
};

enum class ETripleBuffering : uint32_t
{
    Auto,
    On,
    Off
};

// When reliberty (the launcher) shows its menu instead of starting the game right away.
enum class EShowLauncher : uint32_t
{
    SeveralGames,
    Always
};

enum class EButtonPrompts : uint32_t
{
    Auto,
    Xbox,
    PlayStation,
    Keyboard
};

static constexpr int32_t FPS_MIN = 15;
static constexpr int32_t FPS_MAX = 60;

template<typename T, bool isHidden = false>
class ConfigDef final : public IConfigDef
{
    T m_storedValue{};
    T m_sharedValue{};    // while m_isGameOnly
    bool m_isGameOnly{};

public:
    std::string Section{};
    std::string Name{};
    CONFIG_LOCALE* Locale{};
    T DefaultValue{};
    T Value{ DefaultValue };
    std::set<T> InaccessibleValues{};
    std::unordered_map<std::string, T>* EnumTemplate{};
    std::map<T, std::string> EnumTemplateReverse{};
    CONFIG_ENUM_LOCALE(T)* EnumLocale{};
    std::function<void(ConfigDef<T, isHidden>*)> Callback;
    std::function<void(ConfigDef<T, isHidden>*)> LockCallback;
    std::function<void(ConfigDef<T, isHidden>*)> ApplyCallback;
    bool IsLoadedFromConfig{};
    bool IsRestartRequired{};

    // CONFIG_DEFINE
    ConfigDef(std::string section, std::string name, T defaultValue, bool requiresRestart);

    // CONFIG_DEFINE_LOCALISED
    ConfigDef(std::string section, std::string name, CONFIG_LOCALE* nameLocale, T defaultValue, bool requiresRestart);

    // CONFIG_DEFINE_ENUM
    ConfigDef(std::string section, std::string name, T defaultValue, bool requiresRestart, std::unordered_map<std::string, T>* enumTemplate);

    // CONFIG_DEFINE_ENUM_LOCALISED
    ConfigDef(std::string section, std::string name, CONFIG_LOCALE* nameLocale, T defaultValue, bool requiresRestart, std::unordered_map<std::string, T>* enumTemplate, CONFIG_ENUM_LOCALE(T)* enumLocale);

    ConfigDef(const ConfigDef&) = delete;
    ConfigDef(ConfigDef&&) = delete;
    ~ConfigDef();

    bool IsHidden() override;
    void SetHidden(bool hidden) override;
    void ReadValue(toml::v3::ex::parse_result& toml) override;
    void MakeDefault() override;
    std::string_view GetSection() const override;
    std::string_view GetName() const override;
    std::string GetNameLocalised(ELanguage language) const override;
    std::string GetDescription(ELanguage language) const override;
    bool IsDefaultValue() const override;
    const void* GetValue() const override;
    std::string GetValueLocalised(ELanguage language) const override;
    std::string GetValueDescription(ELanguage language) const override;
    std::string GetDefinition(bool withSection = false, bool shared = false) const override;
    std::string ToString(bool strWithQuotes = true, bool shared = false) const override;
    void GetLocaleStrings(std::vector<std::string_view>& localeStrings) const override;
    void SnapToNearestAccessibleValue(bool searchUp) override;
    bool RequiresRestart() override;
    void UpdateStore() override;
    bool IsValueChanged() override;
    bool IsGameOnly() const override;
    void SetGameOnly(bool gameOnly) override;
    void ReadGameValue(toml::v3::ex::parse_result& toml) override;

    operator T() const
    {
        return Value;
    }

    void operator=(const T& other)
    {
        Value = other;
    }
};

#define CONFIG_DECLARE(type, name)                                                       static ConfigDef<type>       name;
#define CONFIG_DECLARE_HIDDEN(type, name)                                                static ConfigDef<type, true> name;

#define CONFIG_DEFINE(section, type, name, defaultValue, requiresRestart)                CONFIG_DECLARE(type, name)
#define CONFIG_DEFINE_HIDDEN(section, type, name, defaultValue, requiresRestart)         CONFIG_DECLARE_HIDDEN(type, name)
#define CONFIG_DEFINE_LOCALISED(section, type, name, defaultValue, requiresRestart)      CONFIG_DECLARE(type, name)
#define CONFIG_DEFINE_ENUM(section, type, name, defaultValue, requiresRestart)           CONFIG_DECLARE(type, name)
#define CONFIG_DEFINE_ENUM_LOCALISED(section, type, name, defaultValue, requiresRestart) CONFIG_DECLARE(type, name)

class Config
{
public:
    #include "config_def.h"

    static std::filesystem::path GetConfigPath();

    // config.toml holds the settings of all games; config-<game>.toml those a game has of its own.
    static void Load();
    static void Save();
    // One setting of config.toml, before Load: for what has to be there when Load runs (the log).
    static void LoadEarly(IConfigDef& def);

    // The game whose own settings are in effect (PlayedGame::key), or none (empty). Replaces the
    // previous game's; Load must have run.
    static void SetGame(const std::string& key);
    static const std::string& GetGame();
};
