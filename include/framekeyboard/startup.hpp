#pragma once
#include "config.hpp"
#include "localization.hpp"
#include <functional>
#include <stdexcept>

namespace framekeyboard {
// Keep a launcher icon outside temporary mounts and replaceable releases.
bool persist_launcher_icon(const fs::path& source, const fs::path& destination);
// In-app updates skip the installer. Upgrade only its original launcher.
void refresh_frame_launcher(const fs::path& home, const fs::path& executable);
// Boot launches from older units lack FRAMEKEYBOARD_SERVICE. Both those and
// marked update successors need the service's no-restart status, unlike manual VR.
int deliberate_exit_status(bool autostart);
// Raised only after unrelated preferences were saved successfully. The two
// startup-related flags retain their prior saved values when unit setup fails.
// Its message is a lead-in by key, which App completes with the reason.
class StartupPreferencesWarning : public std::runtime_error {
  public:
    StartupPreferencesWarning(const std::string& key, ErrorText reason)
        : std::runtime_error(english_text(ui(key, {{"error", reason.english}}))), message_(ui(key)),
          reason_(std::move(reason)) {}
    const UiText& message() const { return message_; }
    const ErrorText& reason() const { return reason_; }

  private:
    UiText message_; // without its {error}
    ErrorText reason_;
};
// Has the user's systemd manager read its unit files again, from SteamOS's
// Desktop too. Throws UiError.
void reload_session_manager();
void save_preferences_with_startup(const Settings& settings, const fs::path& executable,
                                   const fs::path& config_dir, fs::path unit_directory = {},
                                   std::function<void()> reload = {});
// Runs on the preference writer, never the VR loop. Tests supply a private unit
// directory and reload callback; previews never configure session startup.
// Persist runs after configuration succeeds; its failure restores the old unit.
void configure_startup(const Settings& settings, const fs::path& executable, const fs::path& config_dir,
                       fs::path unit_directory = {}, std::function<void()> reload = {},
                       std::function<void()> persist = {});
} // namespace framekeyboard
