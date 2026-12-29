#pragma once
#include "settings_ui.hpp"
#include "shortcuts.hpp"
#include <filesystem>
#include <map>
#include <set>
#include <string>

namespace framekeyboard {
class App;
// Only safe key and macro buttons cross the link. Existing Run buttons and
// application associations stay on their original machine.
ShortcutModel merge_profiles(ShortcutModel incoming, const ShortcutModel& local);
class SettingsSync {
  public:
    SettingsSync(std::filesystem::path worker, std::filesystem::path config,
                 std::filesystem::path models, bool pc);
    ~SettingsSync();
    SettingsSync(const SettingsSync&) = delete;
    SettingsSync& operator=(const SettingsSync&) = delete;
    SettingsCard card() const;
    void command(const std::string& op);
    void poll(App& app, double now);
    bool enabled() const { return enabled_; }
    void headset(std::string id);
    std::string notice() const;
    void save_failed() {
        if (!writing_.empty()) {
            failed_ = true;
        }
    }

  private:
    void start();
    void stop();
    void send(const std::string& command);
    void apply(App& app, const std::string& id);
    std::filesystem::path worker_, config_, models_;
    bool pc_{}, enabled_{}, failed_{};
    int socket_{-1}, child_{-1};
    double next_{}, retry_{};
    std::string state_, writing_, headset_;
    unsigned route_{};
    std::map<std::string, std::string> peers_, candidates_;
    std::set<std::string> downloads_;
};
} // namespace framekeyboard
