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
    void bind(App& app, ModeControls modes = {}) {
        app_ = &app;
        modes_ = std::move(modes);
    }
    bool focused() const;
    bool wait_for_editor(int timeout) const;
    void target(const ModeTarget& target);

  private:
    enum class State { Connecting, Ready, Visible };
    void paint();
    std::unique_ptr<SDL_Window, void (*)(SDL_Window*)> window_;
    State state_{State::Connecting};
    InputStatus input_;
    bool pressed_{};
    bool retry_pressed_{};
    std::string save_error_, language_;
    ModeControls modes_;
    App* app_{};
    std::unique_ptr<SettingsWindow> editor_;
};
} // namespace framekeyboard::pc
