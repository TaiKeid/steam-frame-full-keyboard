#pragma once
#include "input_status.hpp"
#include "tray.hpp"
#include "unicode_mode.hpp"
#include <memory>
#include <utility>

struct SDL_Window;
namespace framekeyboard {
class App;
}
namespace framekeyboard::pc {
class SettingsWindow;
// SDL events belong to the main thread. Poll from the existing VR loop,
// including the hidden-panel path; there is no second rendering timer.
class StatusWindow {
  public:
    enum class Connection { Idle, SteamVR, RemotePlay };
    explicit StatusWindow(InputStatus input = InputStatus::Ready);
    ~StatusWindow();
    StatusWindow(const StatusWindow&) = delete;
    StatusWindow& operator=(const StatusWindow&) = delete;
    bool poll(bool ready, bool visible, bool raise, InputStatus input = InputStatus::Ready,
              Connection connection = Connection::Idle, bool needs_access = false);
    void bind(App& app, ModeControls modes = {});
    bool companion() const { return companion_; }
    bool tray_ready() const { return tray_ && tray_->available(); }
    SDL_Window* handle() const { return window_.get(); }
    bool focused() const;
    bool wait_for_editor(int timeout) const;
    void target(const ModeTarget& target);
    bool take_access_request() { return std::exchange(access_request_, false); }

  private:
    enum class State { Connecting, Ready, Visible };
    void paint();
    void sync_tray();
    void toggle_companion();
    void restore();
    int height() const;
    std::unique_ptr<SDL_Window, void (*)(SDL_Window*)> window_;
    State state_{State::Connecting};
    InputStatus input_;
    Connection connection_{Connection::Idle};
    bool companion_{}, hidden_{}, help_{}, save_failed_{};
    bool needs_access_{}, access_pressed_{}, access_request_{};
    bool companion_pressed_{}, help_pressed_{};
    std::unique_ptr<Tray> tray_;
    bool pressed_{};
    bool retry_pressed_{};
    std::string save_error_, language_;
    ModeControls modes_;
    App* app_{};
    std::unique_ptr<SettingsWindow> editor_;
};
} // namespace framekeyboard::pc
