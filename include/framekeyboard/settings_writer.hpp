#pragma once

#include "config.hpp"
#include "localization.hpp"
#include "shortcuts.hpp"
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>

namespace framekeyboard {
// Owns only preference snapshots, never App/input state. One worker serializes
// atomic writes; pending snapshots coalesce so an older write cannot win later.
class SettingsWriter {
  public:
    using Write = std::function<void(const Settings&)>;
    struct Result {
        ErrorText error;
        // Saved, but the replacement and startup flags kept their old values:
        // the warning's lead-in by key, and what kept them.
        UiText startup_warning;
        ErrorText startup_reason;
        // Streaming support could not follow: its flag as saved. When the
        // startup flags failed in the same save, its warning follows theirs.
        std::optional<bool> streaming_support;
        UiText streaming_warning;
        ErrorText streaming_reason;
        bool reconcile{};
    };
    explicit SettingsWriter(fs::path directory, Write write = {}, Write reconcile = {});
    ~SettingsWriter();
    SettingsWriter(const SettingsWriter&) = delete;
    SettingsWriter& operator=(const SettingsWriter&) = delete;
    // Optional proof for an import whose saved form can equal the old
    // file. A newer, coalesced save must never inherit an older receipt.
    struct Receipt {
        fs::path path;
        std::string token;
        void publish(const std::string& profile_hash = {}) const;
    };
    void enqueue(Settings settings, Receipt receipt = {});
    // Startup/Reload reconcile saved settings without writing JSON or changing profiles.
    void reconcile(Settings settings);
    std::optional<Result> take_result();
    // Queueing belongs to App's thread. It can defer Reload until all older
    // snapshots finish without waiting for the worker's I/O or startup work.
    bool idle();
    // App-thread submissions, including saves coalesced before reaching disk.
    std::uint64_t submissions() const { return submissions_; }
    // Explicit durability barrier for shutdown and tests, never a UI action.
    void flush();
    // shortcuts.json beside config.json (shortcuts.hpp). Loaded on App's
    // thread before any save is queued; saved on the worker, a newer model
    // replacing one not yet written. Without a config folder nothing is read
    // or written.
    ShortcutsLoad load_shortcuts();
    void save_shortcuts(ShortcutModel model, Receipt receipt = {});
    // The newest finished shortcuts save, once nothing newer is queued: no
    // problem when it worked, else why it did not (never quoting the user's
    // content), and whether the file would have passed 512 KB (R410).
    struct ShortcutsSaved {
        std::optional<std::string> problem;
        bool too_large{};
    };
    std::optional<ShortcutsSaved> take_shortcuts_result();
    // A small private file written whole on the worker, such as the record
    // of app names (R362), a newer text replacing one not yet written. Its
    // folder is made if missing. A failure leaves the old file, unreported.
    void save_private(fs::path file, std::string text);

  private:
    void run();
    struct Request {
        Settings settings;
        bool reconcile{};
        Receipt receipt{};
    };
    void queue(Request request);
    // Only the worker touches the store once App's startup load is done.
    ShortcutStore shortcuts_store_;
    std::uint64_t submissions_{};
    bool has_shortcuts_{};
    Write write_, reconcile_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<Request> pending_;
    std::optional<Result> result_;
    bool writing_{}, stopping_{};
    struct ShortcutRequest {
        ShortcutModel model;
        Receipt receipt;
    };
    std::optional<ShortcutRequest> shortcuts_pending_;
    std::optional<ShortcutsSaved> shortcuts_result_;
    bool shortcuts_writing_{};
    std::optional<std::pair<fs::path, std::string>> private_pending_;
    bool private_writing_{};
    std::thread worker_;
};
} // namespace framekeyboard
