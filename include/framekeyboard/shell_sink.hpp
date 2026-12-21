#pragma once

#include "input.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace framekeyboard {
// The text sink (docs/integration.md, Text sink). It sits between App's
// output queue and the real input backend. Off, it passes everything
// through. On, it is the only destination: committed text and named keys
// become numbered events for the shell, and nothing reaches libei, uinput or
// the clipboard. Composition, candidates and the dictation editor never come
// this far, so only committed output can leave the keyboard.
//
// One event is in flight at a time: the output queue waits for the shell's
// `ack` before the next, exactly as it waits for an asynchronous transport.
// A `reject` fails that entry, which the queue keeps for an explicit retry.
class ShellRouter : public KeySink {
  public:
    explicit ShellRouter(KeySink& inner) : inner_(inner) {}
    struct Event {
        enum class Kind { Commit, Key } kind{Kind::Commit};
        std::uint64_t seq{};
        std::string context;
        std::string text; // Commit only; never logged.
        std::string key;  // Logical key ID, such as "Enter" or "KeyA".
        std::vector<std::string> modifiers;
        bool repeat{};
    };
    bool on() const { return on_; }
    // Callers cancel output through the old destination first; anything
    // still in flight is dropped here.
    void set_on(bool on);
    // Every event carries the context it was typed for.
    void set_context(std::string context);
    // Events not yet sent to the shell, in order.
    std::vector<Event> take_events();
    // The shell accepted every event up to `seq`, or rejected one. Answers
    // for another context, or for events not in flight, are ignored.
    void acknowledge(const std::string& context, std::uint64_t seq);
    void reject(const std::string& context, std::uint64_t seq);
    // Every sent event acknowledged and nothing waiting.
    bool settled() const { return !in_flight_ && pending_.empty(); }

    void send(int code, int value) override;
    bool compositor_repeats() const override { return !on_ && inner_.compositor_repeats(); }
    Delivery deliver_key(int code, int value) override;
    void cancel_delivery() override;
    // On, the sink owns readiness: the system backend keeps its connection
    // up, but its pauses and resets do not stop typing into the shell.
    bool pump() override {
        const bool ready = inner_.pump();
        return on_ || ready;
    }
    bool take_input_reset() override {
        const bool reset = inner_.take_input_reset();
        return !on_ && reset;
    }
    bool can_resume() const override { return !on_ && inner_.can_resume(); }
    bool text_available() override { return on_ || inner_.text_available(); }
    bool commit_text(const std::string& text) override;
    bool commit_dictation_text(const std::string& text) override {
        return on_ ? commit_text(text) : inner_.commit_dictation_text(text);
    }
    bool replaces_text() override { return !on_ && inner_.replaces_text(); }
    bool replace_text(std::size_t count, const std::string& text) override {
        return !on_ && inner_.replace_text(count, text);
    }
    bool text_pending() const override { return on_ ? in_flight_.has_value() : inner_.text_pending(); }
    void cancel_text() override;
    void finish_delivery() override;
    void omit_automatic_space() override;
    void set_text_guard(std::function<bool()> guard) override {
        inner_.set_text_guard(std::move(guard));
    }
    void set_private_text(bool value) override { inner_.set_private_text(value); }
    std::size_t delivered_characters() const override;
    bool character_in_flight() const override {
        return on_ ? in_flight_ && in_flight_->answer != InFlight::Answer::Accepted
                   : inner_.character_in_flight();
    }
    std::shared_ptr<const bool> pending_text_ack() override {
        return on_ ? nullptr : inner_.pending_text_ack();
    }
    bool text_failed_unsent() const override { return !on_ && inner_.text_failed_unsent(); }
    bool per_character_delivery() const override { return !on_ && inner_.per_character_delivery(); }
    bool output_blocked() const override { return !on_ && inner_.output_blocked(); }
    // A shortcut keeps the keyboard's own key ID; the target app's
    // physical keymap applies only to normal output.
    int shortcut_code(xkb_keysym_t symbol, int fallback) override {
        return on_ ? fallback : inner_.shortcut_code(symbol, fallback);
    }
    bool single_line_target() const override { return !on_ && inner_.single_line_target(); }
    bool steam_field_target() const override { return !on_ && inner_.steam_field_target(); }
    bool stream_session_target() const override { return !on_ && inner_.stream_session_target(); }
    double keys_through() const override { return on_ ? 0 : inner_.keys_through(); }
    std::uint32_t focused_window() const override { return on_ ? 0 : inner_.focused_window(); }
    std::uint64_t focus_serial() const override { return on_ ? 0 : inner_.focus_serial(); }
    // A shell's field is no app; the bar is off under a shell anyway.
    FocusedApp focused_app() const override { return on_ ? FocusedApp{} : inner_.focused_app(); }
    void set_character_gap(double seconds) override { inner_.set_character_gap(seconds); }
    void set_desktop_paste(Clipboard* clipboard) override { inner_.set_desktop_paste(clipboard); }
    bool uses_desktop_paste(const std::string& text) const override {
        return !on_ && inner_.uses_desktop_paste(text);
    }
    bool desktop_focused() const override { return inner_.desktop_focused(); }
    std::uint32_t desktop_compositor() const override { return inner_.desktop_compositor(); }
    void set_stream_paste(Clipboard* clipboard) override { inner_.set_stream_paste(clipboard); }
    bool stream_focused() const override { return !on_ && inner_.stream_focused(); }
    // On, Cut, Copy and Paste keep the keyboard's own Ctrl+X/C/V key IDs;
    // the shell maps them for its own field.
    EditKeys edit_keys() const override { return on_ ? EditKeys::Standard : inner_.edit_keys(); }
    bool edit_keys_known() const override { return on_ || inner_.edit_keys_known(); }
    void set_terminal_hint(bool terminal) override { inner_.set_terminal_hint(terminal); }
    std::optional<bool> num_lock_state() override {
        return on_ ? std::nullopt : inner_.num_lock_state();
    }

  private:
    struct InFlight {
        Event event;
        enum class Answer { None, Accepted, Rejected } answer{Answer::None};
    };
    // The same request offered again consumes its answer; a new one starts.
    std::optional<bool> answer(const Event& offered);
    std::vector<std::string> modifier_names() const;
    KeySink& inner_;
    bool on_{};
    std::string context_;
    std::uint64_t seq_{};
    std::optional<InFlight> in_flight_;
    std::vector<Event> pending_; // Not yet written to the shell.
    std::vector<int> modifiers_; // Held or latched, in press order.
};
} // namespace framekeyboard
