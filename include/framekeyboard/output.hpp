#pragma once
#include "localization.hpp"

#include "input.hpp"
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <tuple>
#include <utility>

namespace framekeyboard {
// Gamescope's focused window and the activation inside SteamOS Desktop.
struct OutputFocus {
    std::uint32_t window{};
    std::uint64_t serial{};
    bool operator==(const OutputFocus&) const = default;
};
// Where App sends typed text. OutputController delivers it to the target; a
// local editor can take its place. Native key presses stay with KeyboardState.
class TextOutput {
  public:
    virtual ~TextOutput() = default;
    // A held text key: typed once now, then repeated while held.
    virtual bool text_press(unsigned pointer, const std::string& text, double now) = 0;
    virtual bool commit_text(const std::string& text) = 0;
    // A completion suffix stays with the window that received its prefix.
    // Its generated trailing space can be omitted while the suffix is still going out.
    virtual bool commit_completion_text(const std::string& text, OutputFocus, bool = false) {
        return commit_text(text);
    }
    // A swiped word can carry a generated leading space. Local editors just
    // insert it; the queue retains its provenance until it is delivered.
    virtual bool commit_swipe_text(const std::string& text, bool) { return commit_text(text); }
    // A character entered on release (a tap or a flick) has no repeat owner.
    virtual bool commit_key_text(const std::string& text) { return commit_text(text); }
    // Whether replace_text() is one ordered request; otherwise use taps_then_text().
    virtual bool replaces_text() = 0;
    virtual bool replace_text(std::size_t delete_before, const std::string& text) = 0;
    // `count` taps of `code`, then `text` unless it is empty, as one sequence.
    virtual bool taps_then_text(int code, std::size_t count, const std::string& text) = 0;
    // A space, then `text` as its own entry: pressed by `press` (held, it
    // repeats only `text`) or committed. Both are queued before either goes,
    // so text the target refuses keeps both for a retry.
    virtual bool spaced_text(const std::string& text, std::optional<unsigned> press, double now,
                             OutputFocus) {
        return commit_text(" ") && (press ? text_press(*press, text, now) : commit_text(text));
    }
};
// One field-scoped output session. Pointer/legend state stays in KeyboardState;
// transport protocol state stays in the sinks. Only this class orders delivery.
class OutputController : public KeySink, public TextOutput {
  public:
    explicit OutputController(KeySink& target);
    ~OutputController() override;
    static constexpr std::size_t capacity = 32;
    static constexpr std::size_t commit_limit = 32;
    static constexpr std::size_t max_commit_codepoints = capacity * commit_limit;
    bool admit(bool produces_output, double now);
    // Counts delivery failures, so callers can tell that text they assumed
    // was in the target may not be (a failed or timed-out request).
    std::uint64_t failures() const { return failures_; }
    // Counts entries delivered in full. With failures(), tells a sender that
    // its entry arrived, rather than being dropped by a cancel.
    std::uint64_t completed() const { return completed_; }
    // Counts entries ever queued: unchanged means nothing was sent since.
    std::uint64_t queued() const { return queued_; }
    std::size_t pending_entries() const { return queue_.size(); }
    // Counts cancels, each of which drops whatever was still queued.
    std::uint64_t cancels() const { return cancels_; }
    // Optional delivery receipt. Only an interested producer allocates one;
    // entries retain it through an unambiguous explicit retry.
    struct Receipt {
        std::size_t pending{};
        bool invalid{};
        // A native chord's final down was attempted, including a pending or
        // failed result. Before then an interrupted paste is definitely unsent.
        bool native_triggered{};
        OutputFocus destination;
        std::shared_ptr<Receipt> prefix;
    };
    void capture_receipt(std::shared_ptr<Receipt> receipt) { receipt_capture_ = std::move(receipt); }
    // Whether the retry's first character may already have arrived: it was
    // sent when delivery stopped. Not when another window took focus between
    // the characters of a commit, or before the text went out.
    bool retry_uncertain() const { return retry_uncertain_; }
    bool retry_per_character() const { return retry_per_character_; }
    struct TextProgress {
        std::size_t delivered{}; // Acknowledged code points in the entire queue entry.
        bool uncertain{}, one_by_one{};
    };
    // A producer sending a single piece at a time can collect its progress before cancel().
    std::optional<TextProgress> pending_text_progress(const std::string& text) const;
    bool admit(bool produces_output) { return admit(produces_output, now_); }
    // `first_repeat`: how long a held key waits before it repeats. `stream_paced`: into a stream
    // session it repeats only at stream_key_on_the_way (stream_paced_key, R420).
    void native_press(unsigned pointer, const std::vector<int>& codes, int repeat_code, double now,
                      double first_repeat = .5, bool stream_paced = false);
    bool text_press(unsigned pointer, const std::string& text, double now) override;
    void release(unsigned pointer);
    void release_modifier(int code);
    // Whether send() holds this key down: a direct hold not yet let go, by
    // its owner or for text (lift_modifier_holds).
    bool holds(int code) const { return direct_.contains(code); }
    // Ends every hold as if each pointer let go, for a change that keeps the
    // target: held keys come up now, and accepted text and taps still finish
    // in order. cancel() also abandons them, for a target that is gone.
    void release_holds();
    void cancel();
    // Stop a live dictation run before changing targets. Return only the
    // unacknowledged speech, never manual keys, shortcuts or private input.
    struct InterruptedDictation {
        std::string text;
        std::shared_ptr<const bool> ack;
        std::size_t awaiting_bytes{};
        void collect();
    };
    InterruptedDictation interrupt_dictation();
    // Runs `stop`, which cancels output, keeping a rest kept for an explicit
    // retry and the status that asks for it: a gate that only pauses output
    // leaves the retry for once it opens. cancel() itself still drops both.
    template <class Stop> void keeping_retry(Stop&& stop) {
        auto kept = std::exchange(retry_, {});
        auto shown = std::pair{status_, status_changed_};
        stop();
        if (!kept.empty()) {
            retry_ = std::move(kept);
            failed_ = true;
            std::tie(status_, status_changed_) = std::move(shown);
        }
    }
    bool tick(double now);
    bool retry();
    bool retry_available() const { return !retry_.empty(); }
    // Whether the last failure also dropped queued input that no retry
    // repeats: a key, or anything queued after one.
    bool discarded() const { return discarded_; }
    // Whether a sequence of this many entries fits now, so it is never cut short.
    bool can_queue(std::size_t entries) const {
        return enabled_ && !failed_ && queue_.size() + entries <= capacity;
    }
    std::string retry_text() const;
    std::optional<UiText> take_status();
    void set_enabled(bool value);
    bool enabled() const { return enabled_; }

    // Lock synchronization uses the same ordered path as ordinary presses.
    void send(int code, int value) override;
    bool pump() override { return target_.pump(); }
    bool take_input_reset() override { return target_.take_input_reset(); }
    bool can_resume() const override { return target_.can_resume(); }
    bool text_available() override { return target_.text_available(); }
    // A longer composition is admitted as one bounded batch, then delivered
    // in paced commits. True transfers all retry ownership to this queue.
    bool commit_text(const std::string& text) override { return commit(text, Origin::Generated); }
    bool commit_dictation_text(const std::string& text) override {
        return commit(text, Origin::Dictation);
    }
    bool commit_swipe_text(const std::string& text, bool automatic_prefix) override {
        return commit(text, Origin::Generated, automatic_prefix);
    }
    bool commit_completion_text(const std::string& text, OutputFocus destination,
                                bool automatic_suffix = false) override;
    bool commit_key_text(const std::string& text) override { return commit(text, Origin::DirectKey); }
    bool replaces_text() override { return target_.replaces_text(); }
    bool replace_text(std::size_t delete_before, const std::string& text) override;
    // Queues `count` taps of `code`, then `text`, as one sequence admitted
    // once. A failure found while delivering it drops the rest; no later part
    // is admitted again as fresh input. Nothing is queued if `text` is invalid.
    bool taps_then_text(int code, std::size_t count, const std::string& text) override;
    bool spaced_text(const std::string& text, std::optional<unsigned> press, double now,
                     OutputFocus space_focus) override;
    OutputFocus focus() const { return {target_.focused_window(), target_.focus_serial()}; }
    // Entries queued for a swipe stay with the field where it was decoded.
    void set_swipe_target(std::optional<OutputFocus> target, bool caret_dependent = true) {
        swipe_target_ = target;
        caret_dependent_ = target && caret_dependent;
    }
    // A same-window click can move the caret without changing focus. Finish only
    // the submitted request and discard its unsent edit, preserving deliberate keys.
    void cancel_caret_edits();
    bool caret_edits_pending() const { return !caret_edits_.expired(); }
    void keep_direct_keys();
    void drop_automatic_spaces();
    void set_automatic_spaces(bool allowed) {
        automatic_spaces_allowed_ = allowed;
        if (!allowed) {
            drop_automatic_spaces();
        }
    }
    void set_private_text(bool value) override {
        private_text_ = value;
        target_.set_private_text(value);
    }
    // Each repeat gets its order when queued, including native repeats sent immediately.
    std::uint64_t repeats_queued() const { return repeats_queued_; }
    std::uint64_t last_repeat_sent() const { return last_repeat_sent_; }
    // A follow-up edit queues behind an earlier repeat, even when the
    // transport is still blocked. Releasing its owner cancels an unsent repeat.
    bool repeat_precedes_edit(std::uint64_t order) const;
    // Presses `codes` in order as one entry, then releases them in reverse
    // once all are delivered, as a chord such as Shift+Enter. Before each
    // new down, still_valid receives true only for the final, triggering key.
    bool tap(const std::vector<int>& codes, std::function<bool(bool)> still_valid = {},
             std::shared_ptr<Receipt> shortcut = {});
    // The caller holds the chord receipt until the clipboard readers settle.
    // Keep conflicting text in the normal queue for exactly that lifetime.
    void protect_desktop_paste(const std::shared_ptr<Receipt>& chord) { desktop_paste_ = chord; }
    // Retire one guarded chord without cancelling unrelated queued typing.
    void cancel_tap(const std::shared_ptr<Receipt>& receipt);
    bool single_line_target() const override { return target_.single_line_target(); }
    bool steam_field_target() const override { return target_.steam_field_target(); }
    bool stream_session_target() const override { return target_.stream_session_target(); }
    double keys_through() const override { return target_.keys_through(); }
    std::uint32_t focused_window() const override { return target_.focused_window(); }
    std::uint64_t focus_serial() const override { return target_.focus_serial(); }
    FocusedApp focused_app() const override { return target_.focused_app(); }
    void set_character_gap(double seconds) override { target_.set_character_gap(seconds); }
    void set_desktop_paste(Clipboard* clipboard) override { target_.set_desktop_paste(clipboard); }
    bool desktop_focused() const override { return target_.desktop_focused(); }
    std::uint32_t desktop_compositor() const override { return target_.desktop_compositor(); }
    void set_stream_paste(Clipboard* clipboard) override { target_.set_stream_paste(clipboard); }
    bool stream_focused() const override { return target_.stream_focused(); }
    EditKeys edit_keys() const override { return target_.edit_keys(); }
    bool edit_keys_known() const override { return target_.edit_keys_known(); }
    void set_terminal_hint(bool terminal) override { target_.set_terminal_hint(terminal); }
    bool text_pending() const override { return !queue_.empty(); }
    void cancel_text() override { cancel(); }
    int shortcut_code(xkb_keysym_t symbol, int fallback) override {
        return target_.shortcut_code(symbol, fallback);
    }
    bool matches_plain_key(int code, xkb_keysym_t symbol, const std::set<int>& shift) const override {
        return target_.matches_plain_key(code, symbol, shift);
    }
    std::optional<bool> num_lock_state() override { return target_.num_lock_state(); }

  private:
    enum class Origin { Generated, Dictation, DirectKey, Replacement, Completion, CompanionShortcut };
    struct Entry {
        std::string text;
        std::size_t delete_before{}; // Text entries only: deletions sent with the text.
        std::vector<int> codes, acquired;
        std::optional<std::uint64_t> companion_layout;
        std::function<bool(bool)> still_valid; // A clipboard offer may be lost between chord keys.
        std::set<int> released_modifiers;
        std::size_t next{};
        int repeat_code{};
        double first_repeat{.5};
        bool stream_paced{}; // native_press's
        bool repeat_as_taps{}; // A continued swipe deletion has already waited for repeat.
        bool held{}, started{}, waiting{}, repeat{}, paced{};
        // The target took this text and is delivering it. Only then is its
        // delivered-character count about this entry rather than an earlier one.
        bool submitted{};
        bool per_character{}; // Delivery unit of the request, even before its first acknowledgement.
        // For a streaming client, mixed text goes one character at a time
        // (one_by_one): the bytes and characters already delivered.
        bool one_by_one{};
        std::size_t done_bytes{}, done_characters{};
        double repeat_at{};
        std::weak_ptr<Entry> owner;
        std::optional<OutputFocus> swipe_target;
        // One shared lifetime for all pending cursor-dependent entries. The weak
        // reference answers the VR pointer watch without scanning the idle queue.
        std::shared_ptr<char> caret_edit;
        std::shared_ptr<Receipt> receipt;
        OutputFocus
            hold_target{}; // A repeat belongs to the original press, even after its queue drains.
        // After a private hint only collect the already submitted request's result.
        bool finish_only{};
        bool caret_cancelled{}; // Its late result cannot fail later deliberate input.
        Origin origin{Origin::Generated};
        bool automatic_space{}; // The leading space was generated, not explicitly pressed.
        bool private_text{};    // Keyed in, or first dispatched to, a private field.
        std::uint64_t repeat_order{};
    };
    bool enqueue_text(const std::string& text, const std::shared_ptr<Entry>& entry);
    void mark_caret_edit(Entry& entry);
    void end_swipe_holds(const Entry* keep = nullptr);
    void note_queued(Entry& entry, bool count = true, std::shared_ptr<Receipt> receipt = {});
    bool reject_receipt();
    static void retire_receipt(Entry& entry, bool invalid = true);
    bool commit(const std::string& text, Origin origin, bool automatic_prefix = false,
                std::optional<OutputFocus> destination = {}, bool automatic_suffix = false);
    static bool sendable(const std::string& text);
    bool settling() const;
    bool window_moved(OutputFocus current);
    void note_text_time(bool paced, bool fresh_tick);
    void drain(bool fresh_tick = false);
    // `delivered` characters at the start of the front text entry are known
    // to have reached the target; the retry keeps only the rest, whose first
    // character may have arrived too unless `uncertain` is false.
    void fail(std::size_t delivered = 0, bool uncertain = true);
    void drop_holds();
    void retire_moved_holds();
    void release_codes(Entry& entry, std::optional<int> only = {});
    // Ends a direct hold (send): released, or dropped while still queued.
    std::map<int, std::shared_ptr<Entry>>::iterator
    release_direct(std::map<int, std::shared_ptr<Entry>>::iterator held);
    // Lets up direct holds of modifiers already delivered, ahead of text.
    void lift_modifier_holds();
    void status(UiText message);
    KeySink& target_;
    std::deque<std::shared_ptr<Entry>> queue_, retry_;
    std::map<unsigned, std::shared_ptr<Entry>> active_;
    std::map<int, std::shared_ptr<Entry>> direct_;
    std::map<int, unsigned> delivered_;
    double now_{};
    // When the last key entry finished: a streaming client takes the next
    // only stream_key_gap later (drain).
    double last_key_at_{-1};
    static constexpr double stream_key_gap = .02;
    // A held key's repeat: an editing or navigation key into a stream session no faster than the
    // stream passes the same key again, so at most one tap is still on the way when it is let go
    // (R420). Keys that type something keep their speed, as everywhere else.
    double repeat_gap(const Entry& held) const {
        return held.stream_paced && target_.stream_session_target() ? stream_key_on_the_way
                                                                    : key_repeat_gap;
    }
    // A paced composition must let the compositor's temporary keymap settle
    // between chunks. Keep this debt across cancellation and explicit retries.
    double last_text_at_{-1}, text_ready_at_{-1};
    bool text_time_pending_{}, paced_time_pending_{};
    // Gamescope's focused window when the queue's current run of output
    // began. Text accepted for one window never goes on into another, which
    // a click or a closing dashboard can focus mid-run; the rest is kept for
    // a retry, which belongs to the window focused then.
    std::uint32_t window_{};
    std::uint64_t focus_{}; // SteamOS Desktop's activation when window_ was taken.
    std::optional<OutputFocus> swipe_target_;
    bool caret_dependent_{};
    std::weak_ptr<char> caret_edits_;
    std::shared_ptr<Receipt> receipt_capture_;
    std::weak_ptr<Receipt> desktop_paste_;
    std::uint64_t repeats_queued_{}, last_repeat_sent_{};
    bool retry_per_character_{};
    bool retry_uncertain_{true}; // Set by every fail(), which also fills the retry.
    bool automatic_spaces_allowed_{true};
    bool private_text_{};
    bool enabled_{}, failed_{};
    bool discarded_{}; // by the last fail()
    std::uint64_t failures_{}, completed_{}, queued_{}, cancels_{};
    UiText status_;
    bool status_changed_{};
};
} // namespace framekeyboard
