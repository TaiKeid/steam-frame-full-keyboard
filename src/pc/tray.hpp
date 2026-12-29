#pragma once

#include <memory>
#include <string>

namespace framekeyboard::pc {
// Desktop events are consumed on the existing SDL thread. If no tray host
// accepted the item, leave the window in the task switcher on close.
class Tray {
  public:
    enum class Action { None, Show, Quit };
    Tray(std::string show, std::string quit);
    ~Tray();
    bool available() const;
    Action poll();

  private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace framekeyboard::pc
