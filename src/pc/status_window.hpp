#pragma once
#include "input_status.hpp"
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
    explicit StatusWindow(InputStatus input = InputStatus::Ready);
    ~StatusWindow();
    StatusWindow(const StatusWindow&) = delete;
    StatusWindow& operator=(const StatusWindow&) = delete;
    bool poll(bool ready, bool visible, bool raise, InputStatus input = InputStatus::Ready);
    void bind(App& app) {
        app_ = &app;
        refresh_ = true;
    }
    bool focused() const;
    void target(const ModeTarget& target);
    const ModeTarget& current() const { return target_; }
    bool take_mode_change() { return std::exchange(mode_changed_, false); }
    void mode_failed() {
        failed_ = true;
        refresh_ = true;
    }

  private:
    enum class State { Connecting, Ready, Visible };
    void paint();
    std::unique_ptr<SDL_Window, void (*)(SDL_Window*)> window_;
    State state_{State::Connecting};
    InputStatus input_;
    bool mode_changed_{}, refresh_{}, failed_{};
    int pressed_{-1};
    ModeTarget target_;
    std::string notice_;
    App* app_{};
    std::unique_ptr<SettingsWindow> editor_;
};
} // namespace framekeyboard::pc
