#pragma once
#include <filesystem>
#include <functional>
#include <map>
#include <string>

namespace framekeyboard::pc {
// Only Linux defaults to the Ctrl+Shift+U input-method convention.
// Other platforms, including Windows, use native text delivery.
#if defined(__linux__) && !defined(_WIN32)
inline constexpr bool default_ctrl_shift_u = true;
#else
inline constexpr bool default_ctrl_shift_u = false;
#endif
enum class UnicodeMode { Automatic, Direct, Compatibility, ClipboardPaste };
struct ModeTarget {
    std::string app;
    UnicodeMode mode{};
    bool compatibility{default_ctrl_shift_u};
    bool operator==(const ModeTarget&) const = default;
};
using ModeOverrides = std::map<std::string, UnicodeMode>;
// Session-local UI wiring. These preferences never enter the shared VR
// settings draft or the device-sync schema.
struct ModeControls {
    ModeTarget target;
    const ModeOverrides* saved{};
    std::function<bool(const std::string&, UnicodeMode)> set;
    bool ctrl_shift_u{default_ctrl_shift_u};
    std::function<bool(bool)> set_ctrl_shift_u{};
};
class UnicodeModes {
  public:
    explicit UnicodeModes(std::filesystem::path directory = {});
    const ModeOverrides& overrides() const { return overrides_; }
    ModeTarget target(const std::string& id, bool native_text = false) const;
    bool ctrl_shift_u() const { return ctrl_shift_u_; }
    bool set_ctrl_shift_u(bool enabled);
    bool set(const std::string& app, UnicodeMode mode);

  private:
    bool save(const ModeOverrides& overrides, bool ctrl_shift_u) const;
    std::filesystem::path file_;
    ModeOverrides overrides_;
    bool invalid_{};
    bool ctrl_shift_u_{default_ctrl_shift_u};
};

} // namespace framekeyboard::pc
