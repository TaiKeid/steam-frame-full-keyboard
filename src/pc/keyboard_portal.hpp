#pragma once
#include <filesystem>
#include <memory>

namespace framekeyboard::pc {
// One portal connection per local keyboard session. The portal owns consent
// and may decline persistence, require another prompt or revoke access.
class KeyboardPortal {
  public:
    explicit KeyboardPortal(std::filesystem::path config);
    ~KeyboardPortal();
    KeyboardPortal(const KeyboardPortal&) = delete;
    KeyboardPortal& operator=(const KeyboardPortal&) = delete;
    enum class Status { Asking, Granted, Connecting, Connected, Denied, Closed };
    Status poll(bool want_input);
    int take_fd();
    static bool ensure_desktop_entry();
    static bool remembered(const std::filesystem::path& config);

  private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace framekeyboard::pc
