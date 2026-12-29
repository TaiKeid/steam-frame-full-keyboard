#pragma once
#include "terminal_keys.hpp"
#include <cstdint>
#include <memory>
#include <string>

namespace framekeyboard {
// SteamOS's Desktop runs its apps out of Gamescope's sight, so the focused
// program there is only ever kwin_wayland. While attached, the Desktop's own
// KWin runs a few lines of script for this session that send the app ID of
// each newly active window (never its title) to this object over the
// Desktop's session bus, which picks the edit keys. The last app ID is kept
// in memory too, as the Desktop app's identity for the shortcut bar
// (docs/shortcut-bar-design.md, Apps); it is never logged. Nothing is saved
// in the Desktop's settings; the script is unloaded on detaching. systemd's
// sd-bus is loaded at runtime: without it nothing is known.
class DesktopTerminal {
  public:
    DesktopTerminal();
    ~DesktopTerminal();
    DesktopTerminal(const DesktopTerminal&) = delete;
    DesktopTerminal& operator=(const DesktopTerminal&) = delete;
    // Process that launched KWin, or zero if it cannot be identified.
    static std::uint32_t compositor_parent(std::uint32_t compositor);
    // The Desktop's bus address, read from the environment of the process
    // that started its compositor (`compositor` is kwin_wayland's PID, whose
    // own environment is unreadable); empty when unknown. Only that one
    // variable is kept.
    static std::string bus_address(std::uint32_t compositor);
    // Connects to the Desktop's bus at `address`, if not already, and has its
    // KWin report the active window; false when that failed.
    bool attach(const std::string& address);
    bool attached() const { return bus_ != nullptr; }
    bool attached(const std::string& address) const;
    // For poll(): the connection's descriptor (or -1) and events, and how long
    // poll() may sleep in milliseconds: -1 forever, 0 while messages wait.
    int fd() const;
    short events() const;
    int timeout() const;
    // Takes what arrived; true when the active window's kind or app changed. A
    // Desktop that closed, or whose KWin left or restarted, detaches, its
    // keys Standard, until attach() is called again.
    bool process();
    // The keys the Desktop's active window takes; Standard when unknown.
    EditKeys edit_keys() const { return keys_; }
    // Whether KWin reported the active app since attaching.
    bool reported() const { return reported_; }
    // The app ID KWin reported last, as it sent it; empty before a report,
    // after detaching, and while no window is active in the Desktop.
    const std::string& app() const { return app_; }
    // Only a focused Gamescope window supplies a PID. The PC input path
    // matches this to the local compositor before committing text.
    std::uint32_t gamescope_pid() const { return gamescope_pid_; }
    // How many activations KWin reported since this object began, across
    // attachments: each window that became active, a dialog of the same app
    // included (R320).
    std::uint64_t activations() const { return activations_; }

  private:
    struct Bus;
    void detach();
    // The Desktop closed, or its KWin left or restarted, taking the script
    // along: drops the connection and the file without unloading anything.
    void lose_kwin();
    // Deletes the script file written for KWin (script_) once the script is
    // unloaded or its KWin is gone. Not before: KWin reads the file
    // asynchronously after start, and an Active call can come from a stale
    // copy a crashed keyboard left (R259). uninstall.sh removes a file a
    // stopped keyboard left.
    void forget_script();
    std::unique_ptr<Bus> bus_;
    EditKeys keys_{EditKeys::Standard};
    // KWin's unique bus name: only its calls count. kwin_lost_ when it left.
    std::string kwin_;
    // The script file in the runtime folder, while the script is loaded.
    std::string script_;
    std::string app_; // KWin's last report: an app ID, never logged
    bool kwin_lost_{}, more_{}, reported_{};
    std::uint64_t activations_{};
    std::uint32_t gamescope_pid_{};
};
} // namespace framekeyboard
