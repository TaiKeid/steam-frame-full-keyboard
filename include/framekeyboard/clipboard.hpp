#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace framekeyboard {
// Supports explicit paste modes. The keyboard only ever writes: it takes ownership of the clipboard
// and answers requests for its own text, and never asks for anyone else's.
class Clipboard {
  public:
    virtual ~Clipboard() = default;
    // Starts owning the clipboard with `text`. Returns a number for result().
    virtual std::uint64_t write(const std::string& text) = 0;
    // A known compositor must match the Wayland peer. With no PID use only
    // SteamOS's designated nested Plasma socket.
    virtual std::uint64_t write_for_desktop(const std::string& text, std::uint32_t) {
        return write(text);
    }
    // Whether write `number` still owns the clipboard on some display; empty while
    // it is still being set.
    virtual std::optional<bool> result(std::uint64_t number) const = 0;
    // The same, but only a nested desktop session counts: its applications
    // paste from its own clipboard, so owning Gamescope's X displays alone
    // would let Ctrl+V paste whatever the desktop held before.
    virtual std::optional<bool> desktop_result(std::uint64_t number) const { return result(number); }
    // Recheck the current compositor before each paste key, even while a chord waits.
    virtual std::optional<bool> desktop_result_for(std::uint64_t number, std::uint32_t) const {
        return desktop_result(number);
    }
    // A nested desktop cannot supply the clipboard of Gamescope's own apps either.
    virtual std::optional<bool> gamescope_result(std::uint64_t number) const { return result(number); }
    // Reads on each write's destination X display, for the streaming client's history.
    // The simulator and other single-clipboard sinks can also use this as their count.
    virtual std::uint64_t served() const = 0;
    enum class Target { Gamescope, Desktop };
    struct Write {
        std::uint64_t number{};
        Target target{};
        bool operator==(const Write&) const = default;
    };
    // Snapshot for one write and destination, empty if superseded. A second
    // reader can still be receiving data after the first has finished.
    struct Transfers {
        // The worker finishes requests in order. Count queued readers as
        // started immediately, including those behind a stalled pipe.
        std::uint64_t last_complete{}, last_failure{};
        std::size_t writing{};
        // Requests already on the display connection when Paste was pressed
        // may reach their callbacks after the trigger snapshot.
        std::uint64_t excluded{};
        bool completed_after(std::uint64_t mark) const {
            return last_complete > std::max(mark, excluded);
        }
        bool failed_after(std::uint64_t mark) const { return last_failure > std::max(mark, excluded); }
        bool writing_after(std::uint64_t mark) const {
            return writing && started() > std::max(mark, excluded);
        }
        std::uint64_t started() const { return std::max(last_complete, last_failure) + writing; }
        void finish(bool success) {
            const auto request = std::max(last_complete, last_failure) + 1;
            (success ? last_complete : last_failure) = request;
            if (writing) {
                --writing;
            }
        }
    };
    // All three dictation paths keep the same offer under observation until
    // readers have finished and the destination has had time to insert it.
    enum class PasteResult { Waiting, Complete, Uncertain, NotTaken };
    struct PasteWatch {
        std::optional<std::uint64_t> after; // Captured just before the trigger key.
        std::optional<double> last_read;
        PasteResult check(Clipboard* clipboard, Write write, double now, double deadline,
                          bool chord_pending = false);
    };
    virtual std::optional<Transfers> transfers(Write) const { return Transfers{served()}; }
    // Called only when a completed request looks settled. Backends with
    // event queues must also account for readers awaiting dispatch.
    virtual bool paste_quiet(Write, std::uint64_t) { return true; }
    // Called just before the triggering key. Never wait for compositor I/O here.
    virtual std::optional<std::uint64_t> paste_boundary(Write write) {
        const auto readers = transfers(write);
        if (!readers) {
            return {};
        }
        return readers->started();
    }
    // Like write(), but on Gamescope's own X displays only, where a streaming
    // client such as Moonlight reads it: a nested desktop keeps its own
    // clipboard, and its clipboard history doesn't record each character.
    virtual std::uint64_t write_gamescope(const std::string& text) { return write(text); }
    // Who read the text on Gamescope's X displays since served() was
    // `since`, one number per reader (a display and its requesting window);
    // empty when nobody did, and no value when this clipboard can't tell.
    // A paste can then tell an application's read from Gamescope's own.
    virtual std::optional<std::vector<std::uint64_t>> readers_since(std::uint64_t) const { return {}; }
};

// Owns CLIPBOARD on every X display Gamescope runs, as Steam uses :0 and
// the applications it starts use :1, and Gamescope does not copy one to the
// other. Also sets the clipboard of the intended nested Wayland desktop.
// Its compositor keeps its own and copies nothing from Gamescope. Use
// the standard ext data-control protocol or wlroots' older one. XCB and
// Wayland on a thread of its own: unlike Xlib, XCB never ends the process
// when a display goes away. The text stays until another application copies
// or the keyboard exits. Tests pass their own directories, so they never
// touch a real session's clipboard.
std::unique_ptr<Clipboard> make_clipboard(std::filesystem::path x11_sockets = "/tmp/.X11-unix",
                                          std::filesystem::path runtime = {});
// The PC must only publish to its own Wayland session. No display scans
// or X11 fallback. The session compositor serves its XWayland clients.
std::unique_ptr<Clipboard> make_host_clipboard();
} // namespace framekeyboard
