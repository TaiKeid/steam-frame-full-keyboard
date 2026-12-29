#pragma once
#include "clipboard.hpp"
#include "desktop_focus.hpp"
#include "input.hpp"
#include "text_input.hpp"
#include <functional>
#include <libei.h>

namespace framekeyboard {
// The Frame socket and the PC portal both receive a keymap from the EIS keyboard.
using EiXkbContext = std::unique_ptr<xkb_context, decltype(&xkb_context_unref)>;
using EiXkbMap = std::unique_ptr<xkb_keymap, decltype(&xkb_keymap_unref)>;
void read_ei_keymap(ei_device* keyboard, EiXkbContext& context, EiXkbMap& map);
int ei_shortcut_code(xkb_keymap* keymap, xkb_layout_index_t group, xkb_keysym_t symbol, int fallback);
// Infer only the documented gamescope-N-ei naming convention. Unknown names
// require an explicit text socket; an empty result disables text delivery.
fs::path gamescope_text_socket(const fs::path& input_socket, const fs::path& explicit_text = {});

// Connect directly to the running Gamescope compositor. This avoids the
// SteamVR startup-time discovery limitation of a newly created uinput device.
class EiSink : public KeySink {
  public:
    explicit EiSink(const fs::path& socket, const fs::path& text_socket = {},
                    GamescopeText::Clock clock = {});
    ~EiSink() override;
    void send(int code, int value) override;
    bool compositor_repeats() const override { return true; }
    bool pump() override;
    bool take_input_reset() override;
    bool can_resume() const override { return true; }
    bool text_available() override;
    bool commit_text(const std::string& text) override { return commit(text, false); }
    bool commit_dictation_text(const std::string& text) override { return commit(text, true); }
    // Local text always replaces in one ordered input-method request. While that
    // connection is briefly down, replacing fails instead of falling back to
    // separate libei Backspace keys, which would delete the word and type nothing.
    // A streaming client forwards only keys, so there Backspace taps delete
    // (OutputController::taps_then_text).
    bool replaces_text() override { return !stream_now_; }
    bool replace_text(std::size_t delete_before, const std::string& text) override;
    bool text_pending() const override { return (text_ && text_->pending()) || entry_; }
    std::size_t delivered_characters() const override;
    bool character_in_flight() const override;
    bool text_failed_unsent() const override {
        return entry_ && entry_->failed && entry_->dictation_paste && !entry_->dictation_paste->after;
    }
    bool per_character_delivery() const override;
    bool output_blocked() const override { return (text_ && text_->busy()) || entering(); }
    void cancel_text() override;
    void finish_delivery() override;
    std::shared_ptr<const bool> pending_text_ack() override {
        return !entry_ && text_ ? text_->pending_ack() : nullptr;
    }
    void set_text_guard(std::function<bool()> guard) override { text_guard_ = std::move(guard); }
    void set_private_text(bool value) override;
    int shortcut_code(xkb_keysym_t symbol, int fallback) override;
    std::optional<bool> num_lock_state() override { return num_lock_; }
    // The desktop focus watcher's window, an atomic read; it starts with the text path.
    std::uint32_t focused_window() const override { return desktop_ ? desktop_->window().id : 0; }
    std::uint64_t focus_serial() const override {
        return desktop_ ? desktop_->desktop_activations() : 0;
    }
    FocusedApp focused_app() const override { return desktop_ ? desktop_->focused_app() : FocusedApp{}; }
    // Measurement only: forces every multi-character commit to go whole (false)
    // or per character (true) instead of the on_keymap() choice.
    void force_per_character(std::optional<bool> value) { per_character_ = value; }
    // Kept across text reconnections.
    void set_character_gap(double seconds) override;
    // Tests replace Gamescope's focus with their own answer.
    void set_desktop_focus(std::function<bool()> focused) { desktop_focused_ = std::move(focused); }
    void set_desktop_paste(Clipboard* clipboard) override { desktop_paste_ = clipboard; }
    bool uses_desktop_paste(const std::string& text) const override {
        return desktop_paste_ && desktop_now_ && needs_entry(text);
    }
    bool desktop_focused() const override { return desktop_now_; }
    std::uint32_t desktop_compositor() const override {
        return desktop_ && !desktop_focused_ ? desktop_->desktop_compositor() : 0;
    }
    // Tests replace the streaming client's focus with their own answer.
    void set_stream_focus(std::function<bool()> focused) { stream_focused_ = std::move(focused); }
    void set_stream_paste(Clipboard* clipboard) override { stream_paste_ = clipboard; }
    bool stream_focused() const override { return stream_now_; }
    // The desktop focus watcher's answer, an atomic read.
    EditKeys edit_keys() const override;
    bool edit_keys_known() const override;
    void set_terminal_hint(bool terminal) override { terminal_hint_ = terminal; }
    // Tests replace the focused program's kind with their own answer.
    void set_edit_keys(std::function<EditKeys()> keys) { edit_keys_ = std::move(keys); }
    // How long a paste waits for the application to take the clipboard's text.
    static constexpr double paste_wait = 2;
    // The pause between the key events of Unicode entry. IBus reorders keys
    // that arrive closer together (measured on the Frame: none at 0 ms, exact at 5 ms).
    static constexpr double entry_gap = .005;
    // How long a streaming client's paste waits for no one to read the
    // clipboard before its shortcut, as Gamescope reads every new one.
    static constexpr double stream_quiet = .03;
    // How long after the client's last read its paste counts as done:
    // Moonlight reads twice, a round trip apart.
    static constexpr double stream_settle = .01;
    EiSink(const EiSink&) = delete;
    EiSink& operator=(const EiSink&) = delete;

  private:
    // Text typed into a nested desktop as IBus Unicode entry: Ctrl+Shift+U,
    // the code point in hex, Space, as plain key events that the desktop's
    // own keymap reads correctly. Gamescope's temporary keymap cannot reach it.
    // With a paste clipboard, the keys are the target's paste chord instead
    // (Ctrl+V, or a terminal's own), sent once the clipboard holds the text,
    // and the entry ends when an application takes it. A streaming client
    // forwards Gamescope's keys as physical ones, so its text always goes by
    // its own paste shortcut (stream).
    struct Entry {
        std::string text;
        std::size_t deletions{};
        std::vector<std::pair<int, int>> keys;
        std::vector<std::size_t> character_ends; // key index after each character
        std::size_t next{};
        double next_at{};
        bool failed{}, uncertain{};
        std::optional<std::uint64_t> write; // the clipboard write a paste waits for
        std::size_t paste_at{};             // key index of Ctrl+V's first event
        std::size_t paste_trigger{};        // key index after the paste key's down
        std::uint64_t served{}; // Stream reader history, or the last Desktop request started before V.
        std::optional<Clipboard::PasteWatch> dictation_paste;
        double deadline{};
        std::optional<double> clipboard_since; // When Ctrl+V first waited for the clipboard.
        bool taken{};
        bool stream{}; // For a streaming client: its clipboard and focus.
        // When the clipboard was first held, and since when no one read it.
        std::optional<double> owned_at, quiet_since;
        // After a streaming client's shortcut: whether anyone read the
        // clipboard, and when the client last did.
        bool read{};
        std::optional<double> read_at;
        // No one read the paste: its text may still be typed.
        bool unread{};
        bool stopped{}; // Result stays owned, but no more entry keys may go out.
        bool private_text{};
        bool no_fallback{}; // A private hint forbids restarting an unread public paste elsewhere.
        std::pair<std::uint32_t, std::uint64_t> focus;
    };
    static std::size_t entered(const Entry& entry);
    bool desktop_target();
    bool stream_target();
    // Reads Gamescope's focus: the nested Desktop's, or a streaming client's.
    void follow_focus();
    Clipboard* entry_clipboard(const Entry& entry) const {
        return entry.private_text ? nullptr : entry.stream ? stream_paste_ : desktop_paste_;
    }
    bool needs_entry(const std::string& text) const;
    bool commit(const std::string& text, bool dictation);
    bool enter(const std::string& text, std::size_t deletions, bool dictation = false);
    void advance_entry();
    void follow_stream_reads(Entry& entry, const Clipboard* clipboard);
    void release_entry_keys();
    bool entering() const {
        return entry_ && !entry_->failed && !entry_->unread && !entry_->stopped &&
               (entry_->next < entry_->keys.size() || (entry_->write && !entry_->taken));
    }
    void read_keymap();
    bool on_keymap(const std::string& text) const;
    void service_text();
    void disconnect_text();
    bool text_continuation_allowed() const;
    bool connect();
    void connection_lost();
    std::unique_ptr<xkb_context, decltype(&xkb_context_unref)> xkb_{nullptr, xkb_context_unref};
    std::unique_ptr<xkb_keymap, decltype(&xkb_keymap_unref)> keymap_{nullptr, xkb_keymap_unref};
    xkb_layout_index_t group_{};
    std::optional<bool> per_character_;
    double character_gap_{GamescopeText::default_character_gap};
    std::optional<bool> num_lock_;
    fs::path socket_, text_socket_;
    std::unique_ptr<GamescopeText> text_;
    // Only the delivery result survives loss of the socket, never the text.
    std::size_t disconnected_acknowledged_{};
    bool disconnected_in_flight_{};
    std::optional<Entry> entry_;
    std::size_t entry_delivered_{};
    bool last_entry_{}, desktop_now_{}, stream_now_{};
    std::pair<std::uint32_t, std::uint64_t> text_focus_;
    std::function<bool()> text_guard_;
    bool private_text_{};
    // Started by the first question about the focused app: Cut, Copy and
    // Paste ask it every frame, so it watches from the start.
    mutable std::unique_ptr<DesktopFocus> desktop_;
    DesktopFocus* desktop_focus() const;
    std::function<bool()> desktop_focused_, stream_focused_;
    std::function<EditKeys()> edit_keys_;
    bool terminal_hint_{};
    Clipboard* desktop_paste_{};
    Clipboard* stream_paste_{};
    // Who read the clipboard before a streaming client's shortcut, as
    // Gamescope does: their reads never count as the client's. Who took a
    // paste is never one of them, even when its late read lands before the
    // next shortcut. Both start again when a streaming client takes focus.
    std::set<std::uint64_t> stream_readers_, stream_takers_;
    GamescopeText::Clock clock_;
    double text_retry_at_{}, text_retry_delay_{1};
    double retry_at_{}, retry_delay_{1}, connect_deadline_{};
    ei* context_{};
    ei_device* keyboard_{};
    bool resumed_{}, disconnected_{}, input_reset_{};
    std::uint32_t sequence_{};
    std::set<int> held_;
};
} // namespace framekeyboard
