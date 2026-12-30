#pragma once
#include "companion.hpp"
#include "localization.hpp"
#include "placement_store.hpp"
#include "settings_ui.hpp"
#include "shortcuts.hpp"
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <utility>

namespace framekeyboard {
class App;
// Only safe key and macro buttons cross the link. Existing Run buttons and
// application associations stay on their original machine.
struct ProfileChanges {
    std::set<std::string> returned, deleted;
    std::map<std::string, std::string> migrations;
    struct LocalRun {
        std::string id;
        bool removed{};
    };
    std::map<std::string, std::vector<LocalRun>> local_runs;
};
ShortcutModel merge_profiles(ShortcutModel incoming, const ShortcutModel& local,
                             const ProfileChanges& changes = {});
class SettingsSync {
  public:
    SettingsSync(std::filesystem::path worker, std::filesystem::path config,
                 std::filesystem::path models, bool pc, const Localization& locale);
    ~SettingsSync();
    SettingsSync(const SettingsSync&) = delete;
    SettingsSync& operator=(const SettingsSync&) = delete;
    SettingsCard card(bool in_vr = false) const;
    std::string pairing_field() const;
    void command(const std::string& op);
    void poll(App& app, double now);
    bool enabled() const { return enabled_; }
    void headset(std::string id);
    void companion_mode(bool on);
    void play_client(unsigned pid);
    CompanionLink& companion() { return play_; }
    bool streaming() const { return streaming_; }
    unsigned panel_route() const { return route_; }
    bool away() const { return streaming_ && away_; }
    void desktop_page(bool selected);
    bool sample_requested() const { return sample_requested_; }
    void depart(const std::optional<PanelSnapshot>& panel);
    void publish_panel(const PanelSnapshot& panel);
    std::optional<PanelSnapshot> take_panel() { return std::exchange(incoming_panel_, {}); }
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
    bool can_apply(App& app) const;
    void apply(App& app, const std::string& id);
    std::filesystem::path worker_, config_, models_;
    const Localization& locale_;
    bool pc_{}, enabled_{}, failed_{};
    int socket_{-1}, child_{-1};
    double next_{}, retry_{};
    std::string state_, writing_, headset_;
    std::uint64_t import_submissions_{};
    unsigned route_{};
    bool streaming_{}, away_{}, sample_requested_{};
    std::optional<bool> desktop_;
    std::string sent_panel_;
    std::optional<PanelSnapshot> incoming_panel_;
    std::map<std::string, std::string> peers_, candidates_;
    std::string setup_link_;
    bool companion_mode_{};
    unsigned play_pid_{};
    CompanionLink play_{[this](const auto& message) { send(message); }};
};
} // namespace framekeyboard
