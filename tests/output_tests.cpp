#include "framekeyboard/output.hpp"
#include "framekeyboard/shell_sink.hpp"

#include <iostream>
#include <linux/input-event-codes.h>
#include <stdexcept>

using namespace framekeyboard;
namespace {
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
struct Transport : KeySink {
    std::vector<std::string> events;
    bool pending{}, done{}, success{true}, slow_keys{}, native_pending{}, native_done{};
    bool native_success{true}, barrier{};
    bool refuse{};           // Rejects new text before submitting it, as an unready transport does.
    std::size_t delivered{}; // Characters of a failed commit already acknowledged.
    std::uint32_t window{};  // Gamescope's focused window; 0 names none.
    bool between{};          // A per-character commit waits to send its next character.
    std::string text;
    void send(int code, int value) override {
        events.push_back(std::to_string(code) + ":" + std::to_string(value));
    }
    Delivery deliver_key(int code, int value) override {
        if (!slow_keys || value == 0) {
            send(code, value);
            return Delivery::Success;
        }
        if (native_pending) {
            if (!native_done) {
                return Delivery::Waiting;
            }
            native_pending = false;
            return native_success ? Delivery::Success : Delivery::Failure;
        }
        send(code, value);
        native_pending = true;
        native_done = false;
        return Delivery::Waiting;
    }
    bool commit_text(const std::string& value) override {
        if (pending) {
            require(value == text, "pending text must stay immutable");
            if (!done) {
                return false;
            }
            pending = false;
            return success;
        }
        if (refuse) {
            return false; // `delivered` keeps describing the previous commit.
        }
        events.push_back(value);
        text = value;
        pending = true;
        done = false;
        return false;
    }
    bool replaces_text() override { return true; }
    bool replace_text(std::size_t delete_before, const std::string& value) override {
        if (pending) {
            return commit_text(value); // Same pending request and result.
        }
        events.push_back("-" + std::to_string(delete_before) + ":" + value);
        text = value;
        pending = true;
        done = false;
        return false;
    }
    bool text_pending() const override { return pending; }
    std::size_t delivered_characters() const override { return delivered; }
    bool character_in_flight() const override { return pending && !between; }
    bool output_blocked() const override { return barrier || pending; }
    void cancel_text() override { pending = false; }
    void cancel_delivery() override { pending = native_pending = false; }
    std::uint32_t focused_window() const override { return window; }
};
void character(OutputController& output, unsigned pointer, const std::string& text, double now = 1) {
    require(output.admit(true), "character admitted");
    require(output.text_press(pointer, text, now), "character queued");
    output.release(pointer);
}
void queued_companion_chord() {
    struct Remote : Transport {
        std::uint64_t layout{};
        bool stream_session_target() const override { return true; }
        std::optional<std::uint64_t> key_layout(int code) const override {
            return code == KEY_A ? std::optional{layout} : std::nullopt;
        }
    } sink;
    OutputController output(sink);
    output.set_enabled(true);
    character(output, 0, "a");
    require(output.tap({KEY_LEFTCTRL, KEY_A}), "queue companion chord");
    ++sink.layout;
    sink.done = true;
    output.tick(2);
    require(sink.events.size() == 1 && !output.text_pending(), "queued chord used an obsolete map");
    require(output.admit(true) && output.tap({KEY_LEFTCTRL, KEY_A}) && sink.events.size() == 5,
            "fresh chord blocked after layout change");
}
void ordering() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    character(output, 0, "a");
    character(output, 1, "b");
    require(!output.take_status(), "normal pending text and queued presses stay silent");
    require(output.admit(true), "Backspace admitted behind characters");
    output.native_press(2, {KEY_BACKSPACE}, KEY_BACKSPACE, 1);
    output.release(2);
    character(output, 3, "c");
    require(sink.events == std::vector<std::string>{"a"}, "later output waits for the first result");
    sink.done = true;
    output.tick(2);
    require(!output.take_status(), "the next pending delivery stays silent");
    require(sink.events == std::vector<std::string>{"a", "b"}, "second character follows first ack");
    sink.done = true;
    output.tick(3);
    require(sink.events == std::vector<std::string>{"a", "b", "14:1", "14:0", "c"},
            "text, Backspace and text preserve press order and release pairing");
    sink.done = true;
    output.tick(4);
    require(!output.text_pending(), "last result consumed after release");
    require(!output.take_status(), "successful delivery does not flash the status area");
}
void failure_and_retry() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    character(output, 0, "a");
    character(output, 1, "b");
    output.native_press(2, {KEY_BACKSPACE}, KEY_BACKSPACE, 1);
    output.release(2);
    character(output, 3, "c");
    sink.done = true;
    sink.success = false;
    output.tick(2);
    require(sink.events == std::vector<std::string>{"a"} && output.retry_text() == "ab",
            "failed text retains only the prefix before discarded native actions");
    require(output.take_status()->key.find("discarded") != std::string::npos,
            "discarded native actions are reported");
    output.tick(100);
    require(sink.events.size() == 1, "failed delivery never retries automatically");
    sink.barrier = true;
    require(!output.retry() && sink.events.size() == 1, "retry respects a late compositor barrier");
    sink.barrier = false;
    sink.success = true;
    require(output.retry(), "one explicit retry admits the retained prefix");
    sink.done = true;
    output.tick(101);
    sink.done = true;
    output.tick(102);
    require(sink.events == std::vector<std::string>{"a", "a", "b"},
            "retry never replays Backspace or text beyond its boundary");
}
// A per-character commit can time out after some characters were acknowledged
// ("hé" of "héllo"); retrying the whole text would type them twice.
void partial_retry() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    require(output.admit(true) && output.commit_text("héllo"), "word queued");
    require(output.admit(true) && output.commit_text(" next"), "later text queued");
    sink.delivered = 2;
    sink.done = true;
    sink.success = false;
    output.tick(2);
    require(output.retry_text() == "llo next",
            "retry keeps only the unacknowledged rest and later text");
    sink.delivered = 0;
    sink.success = true;
    require(output.retry(), "the rest can be retried");
    sink.done = true;
    output.tick(3);
    sink.done = true;
    output.tick(4);
    require(sink.events == std::vector<std::string>{"héllo", "llo", " next"},
            "acknowledged characters are never typed again");
    require(output.admit(true) && output.commit_text("again"), "next word queued");
    sink.done = true;
    sink.success = false;
    output.tick(5);
    require(output.retry_text() == "again",
            "a failure with nothing acknowledged retries the whole text");
}
// A per-character commit leaves its acknowledged count behind after success.
// A later text refused before submission delivered nothing of its own, so that
// count must not trim it, nor read past a shorter text's end.
void stale_delivery_count() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    require(output.admit(true) && output.commit_text("abcdefghij"), "first word queued");
    sink.delivered = 9; // What a successful ten-character commit leaves.
    sink.done = true;
    output.tick(2);
    require(!output.text_pending() && output.completed() == 1, "first word delivered");
    sink.refuse = true;
    require(!output.commit_text("xyz"),
            "a synchronous refusal stays with the composer instead of a trimmed retry");
    require(!output.retry_available() && output.failures() == 1,
            "the refused text was neither trimmed nor handed to the retry");

    Transport queued;
    OutputController behind(queued);
    behind.set_enabled(true);
    require(behind.admit(true) && behind.commit_text("first"), "pending word queued");
    require(behind.admit(true) && behind.commit_text("0123456789"), "next word waits behind it");
    queued.delivered = 4;
    queued.done = true;
    queued.refuse = true;
    behind.tick(2);
    require(behind.retry_text() == "0123456789",
            "queued text refused before submission is retried whole");

    Transport overcount;
    OutputController bounded(overcount);
    bounded.set_enabled(true);
    require(bounded.admit(true) && bounded.commit_text("abc"), "short word queued");
    overcount.delivered = 50; // A count beyond the text's three characters.
    overcount.done = true;
    overcount.success = false;
    bounded.tick(2);
    require(!bounded.retry_available() && bounded.failures() == 1,
            "a count beyond the text ends at the text instead of reading past it");
}
// A replacement that timed out may still have been applied. Retrying it would
// delete again, reaching text before the word ("Xhello" -> "Xhi" -> "hi").
void ambiguous_replacement() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    character(output, 0, "a");
    require(output.replace_text(5, "hi"), "replacement queued behind text");
    character(output, 1, "b");
    sink.done = true;
    sink.success = false;
    output.tick(2);
    require(output.retry_text() == "a", "a failure before a replacement keeps only the text before it");
    sink.success = true;
    require(output.retry(), "the retained text can be retried");
    sink.done = true;
    output.tick(3);
    require(sink.events == std::vector<std::string>{"a", "a"}, "the replacement is not replayed");

    require(output.replace_text(5, "hi"), "replacement queued");
    sink.done = true;
    sink.success = false; // The compositor's answer arrived after the deadline.
    output.tick(4);
    require(output.retry_text().empty() && !output.retry(),
            "a replacement with unknown delivery is never retried");
    require(sink.events == std::vector<std::string>{"a", "a", "-5:hi"},
            "the deletion was sent exactly once");
}
void held_keys() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    character(output, 0, "a");
    output.native_press(1, {KEY_BACKSPACE}, KEY_BACKSPACE, 1);
    output.tick(20);
    require(sink.events == std::vector<std::string>{"a"}, "queued held key never repeats early");
    sink.done = true;
    output.tick(20);
    output.tick(20.49);
    require(sink.events == std::vector<std::string>{"a", "14:1"},
            "repeat delay begins at delivery, not acceptance");
    output.tick(20.51);
    output.release(1);
    output.tick(100);
    require(sink.events == std::vector<std::string>{"a", "14:1", "14:2", "14:0"},
            "held key repeats and receives exactly one release");
}
// A press keeps its destination after the initial output run drains (R469).
void released_repeat_keeps_other_modifier_holds() {
    for (const bool ack_before_release : {false, true}) {
        NullSink unused;
        ShellRouter sink(unused);
        sink.set_on(true);
        sink.set_context("field");
        OutputController output(sink);
        output.set_enabled(true);
        output.send(KEY_LEFTCTRL, 1);
        output.native_press(0, {KEY_LEFTCTRL, KEY_LEFT}, KEY_LEFT, 10);
        for (const auto& event : sink.take_events()) {
            sink.acknowledge(event.context, event.seq);
        }
        output.tick(10);
        output.tick(10.6);
        const auto repeats = sink.take_events();
        require(repeats.size() == 1 && repeats.front().repeat, "Left repeat awaits its acknowledgment");
        if (ack_before_release) {
            sink.acknowledge(repeats.front().context, repeats.front().seq);
            output.tick(10.601);
        }
        output.release(0);
        output.tick(10.602);
        if (!ack_before_release) {
            sink.acknowledge(repeats.front().context, repeats.front().seq);
        }
        output.native_press(1, {KEY_LEFTCTRL, KEY_S}, KEY_S, 11);
        output.tick(11);
        const auto chord = sink.take_events();
        require(chord.size() == 1 && chord.front().key == "KeyS" && !chord.front().modifiers.empty(),
                "releasing a repeat preserves the independent Ctrl hold in either ack order");
    }
}
void completion_synchronous_refusal_ownership() {
    struct Immediate : Transport {
        bool refuse_all{}, refuse_space{};
        bool commit_text(const std::string& value) override {
            if (refuse_all || (refuse_space && value == " ")) {
                return false;
            }
            events.push_back(value);
            return true;
        }
    } sink;
    OutputController output(sink);
    output.set_enabled(true);
    sink.refuse_all = true;
    require(!output.commit_completion_text("lo ", output.focus(), true) && !output.retry_available() &&
                sink.events.empty(),
            "an immediately refused short suffix leaves its suggestion responsible for retry");
    sink.refuse_all = false;
    sink.refuse_space = true;
    require(output.commit_completion_text("lo ", output.focus(), true) && output.retry_text() == " " &&
                sink.events == std::vector<std::string>{"lo"},
            "a delivered suffix transfers ownership and only the refused space is retained");
    sink.refuse_space = false;
    require(output.retry() && sink.events == std::vector<std::string>{"lo", " "},
            "retrying the space never duplicates the suffix");
}
void completion_automatic_space_ownership() {
    for (const bool retry : {false, true}) {
        Transport sink;
        sink.window = 7;
        OutputController output(sink);
        output.set_enabled(true);
        require(output.commit_completion_text("lo ", output.focus(), true), "suffix and space admitted");
        require(sink.events == std::vector<std::string>{"lo"}, "the suffix goes before its space");
        if (retry) {
            sink.done = true;
            sink.success = false;
            output.tick(1);
            require(output.retry_text() == "lo ", "the retry owns the complete unsent suffix and space");
        }
        output.set_automatic_spaces(false);
        output.set_automatic_spaces(true); // Returning to text never restores an omitted space.
        if (retry) {
            require(output.retry_text() == "lo", "no-space hint removes the retry's generated space");
            sink.success = true;
            require(output.retry(), "the suffix remains retryable in its prefix's window");
        }
        sink.done = true;
        output.tick(2);
        require(!output.text_pending() && sink.events.back() == "lo",
                "no generated space follows the active suffix");
        require(output.commit_key_text(" ") && sink.events.back() == " ", "an explicit space survives");
    }
    struct Stream : Transport {
        bool stream_focused() const override { return true; }
    } sink;
    OutputController output(sink);
    output.set_enabled(true);
    require(output.commit_completion_text("loé ", output.focus(), true), "paced suffix admitted");
    output.set_automatic_spaces(false);
    output.set_automatic_spaces(true);
    for (int i = 0; i < 5; ++i) {
        sink.done = true;
        output.tick(3 + i);
    }
    require(sink.events == std::vector<std::string>{"l", "o", "é"} && !output.text_pending(),
            "a no-space hint during per-character output removes the still-unsent trailing space");
    Transport full;
    OutputController bounded(full);
    bounded.set_enabled(true);
    for (std::size_t i = 0; i < OutputController::capacity - 1; ++i) {
        require(bounded.commit_key_text("a"), "queue filled to its final slot");
    }
    const auto before = bounded.queued();
    require(!bounded.commit_completion_text("lo ", bounded.focus(), true) &&
                bounded.queued() == before &&
                bounded.pending_entries() == OutputController::capacity - 1,
            "one free slot cannot admit half of a suffix-and-space sequence");
}
void completion_suffix_keeps_prefix_focus() {
    struct Desktop : Transport {
        std::uint64_t serial{1};
        std::uint64_t focus_serial() const override { return serial; }
    };
    for (const bool activation : {false, true}) {
        for (const bool failed_first : {false, true}) {
            Desktop sink;
            sink.window = 7;
            OutputController output(sink);
            output.set_enabled(true);
            output.tick(1);
            if (!failed_first) {
                character(output, 0, "l");
            }
            require(output.commit_completion_text("lo ", output.focus()), "completion admitted for A");
            if (failed_first) {
                sink.done = true;
                sink.success = false;
                output.tick(1.1);
                require(output.retry_text() == "lo ", "same-target suffix failure can be retried");
            }
            const auto sent = sink.events.size();
            if (activation) {
                ++sink.serial;
            } else {
                ++sink.window;
            }
            sink.done = sink.success = true;
            output.tick(2);
            output.retry();
            output.tick(3);
            require(sink.events.size() == sent && !output.retry_available(),
                    "a queued or failed completion suffix never moves to B on Enter");
        }
    }
}
void held_repeats_keep_press_focus() {
    struct Desktop : Transport {
        std::uint64_t serial{1};
        std::uint64_t focus_serial() const override { return serial; }
    };
    for (const bool activation : {false, true}) {
        for (const bool native : {false, true}) {
            for (const bool queued : {false, true}) {
                Desktop sink;
                sink.window = 7;
                OutputController output(sink);
                output.set_enabled(true);
                output.tick(1);
                if (native) {
                    output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 1);
                    output.native_press(1, {KEY_BACKSPACE}, KEY_BACKSPACE, 1);
                } else {
                    require(output.text_press(0, "1", 1), "digit pressed in A");
                    sink.done = true;
                    output.tick(1.1);
                }
                if (queued) {
                    sink.barrier = !native;
                    sink.slow_keys = native;
                    output.tick(1.7);
                }
                const auto before = sink.events.size();
                if (activation) {
                    ++sink.serial;
                } else {
                    ++sink.window;
                }
                output.tick(1.8);
                require(sink.events.size() == before + (native ? 1 : 0),
                        "focus loss sends only the shared native release, never another repeat");
                require(!output.retry_available(), "a retired repeat cannot become retry text");
                sink.barrier = sink.slow_keys = false;
                sink.window = 7;
                sink.serial = 1;
                const auto released = sink.events.size();
                output.tick(2.5);
                require(sink.events.size() == released, "returning to A cannot revive the old hold");
                if (native) {
                    output.native_press(2, {KEY_BACKSPACE}, KEY_BACKSPACE, 3);
                    output.release(2);
                } else {
                    require(output.text_press(2, "2", 3), "a fresh press is accepted");
                    output.release(2);
                }
                require(sink.events.size() > released, "a deliberate fresh press still types");
            }
        }
    }
}
void blocked_repeat_can_still_be_released() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    require(output.text_press(0, "1", 1), "digit submitted");
    sink.done = true;
    output.tick(1);
    const auto before = output.repeats_queued();
    sink.barrier = true;
    output.tick(1.51);
    require(output.repeat_precedes_edit(before) && output.last_repeat_sent() == before,
            "an edit would queue behind the blocked repeat");
    output.release(0);
    require(!output.repeat_precedes_edit(before), "releasing the digit cancels its unsent repeat");
    sink.barrier = false;
    output.tick(1.6);
    require(sink.events == std::vector<std::string>{"1"}, "only the original digit reached the field");
}
void release_and_capacity() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 1);
    for (unsigned i = 0; i < OutputController::capacity; ++i) {
        character(output, i + 1, "x");
    }
    require(!output.admit(true), "press beyond queue bound is rejected");
    require(output.take_status()->key.find("full") != std::string::npos, "queue bound has a status");
    output.release(0);
    require(sink.events == std::vector<std::string>{"14:1", "14:0"},
            "full queue cannot prevent a delivered key's release");
    output.tick(2);
    require(sink.events.back() == "x", "queued text starts after the physical hold ends");
    output.cancel();
    sink.done = true;
    output.tick(3);
    require(sink.events.size() == 3, "cancellation never drains the old queue");
}
void modifier_snapshot() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    character(output, 0, "a");
    output.native_press(1, {KEY_LEFTCTRL, KEY_C}, KEY_C, 1);
    output.release_modifier(KEY_LEFTCTRL);
    sink.done = true;
    output.tick(2);
    output.release(1);
    require(sink.events == std::vector<std::string>{"a", "29:1", "46:1", "29:0", "46:0"},
            "queued chord retains press-time modifiers even when released before delivery");
}
void native_acknowledgement() {
    Transport sink;
    sink.slow_keys = true;
    OutputController output(sink);
    output.set_enabled(true);
    output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 1);
    output.release(0);
    character(output, 1, "b");
    require(sink.events == std::vector<std::string>{"14:1", "14:0"},
            "release passes while native acknowledgement still blocks later text");
    sink.native_done = true;
    sink.native_success = false;
    output.tick(2);
    require(sink.events.size() == 2 && !output.text_pending(),
            "failed native action discards subsequent text even after its release");
}
void delayed_admission_clock() {
    Transport sink;
    sink.slow_keys = true;
    OutputController output(sink);
    output.set_enabled(true);
    output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 1);
    sink.native_done = true;
    require(output.admit(true, 20), "a new key consumes an earlier native acknowledgement");
    output.tick(20.1);
    require(sink.events == std::vector<std::string>{"14:1"},
            "a long gap before admission cannot start repeat from an old frame timestamp");
    output.release(0);
}
void composition_ownership() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    character(output, 0, "a");
    sink.done = true;
    sink.success = false;
    require(output.commit_text("preedit"),
            "accepted preedit transfers ownership even if an earlier result fails during enqueue");
    require(output.retry_text() == "apreedit" && sink.events == std::vector<std::string>{"a"},
            "failed prefix and accepted preedit are retained once, without another transport send");
}
std::string repeated(const std::string& character, std::size_t count) {
    std::string result;
    while (count-- > 0) {
        result += character;
    }
    return result;
}
void long_composition() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    const auto first = repeated("日", 32);
    require(output.commit_text(first + "月"), "a 33-character composition transfers ownership");
    require(sink.events == std::vector<std::string>{first}, "only the first transport chunk starts");
    sink.done = true;
    output.take_status();
    require(output.tick(1), "acknowledging a chunk reports progress");
    require(!output.tick(1.119), "an unchanged settling wait does not request UI redraws");
    require(sink.events.size() == 1, "the next chunk waits beyond the temporary keymap reset");
    require(output.tick(1.121), "starting the next chunk reports progress");
    require(sink.events == std::vector<std::string>{first, "月"},
            "UTF-8 chunks split on character boundaries");
    sink.done = true;
    output.tick(2);
    require(!output.text_pending(), "both chunks complete");
    character(output, 0, "next", 2.01);
    require(sink.events.size() == 2, "following input cannot immediately replace the last chunk's map");
    output.tick(2.121);
    require(sink.events.back() == "next", "following input resumes after the paced chunk");
}
void long_composition_capacity() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    for (unsigned i = 0; i < OutputController::capacity - 1; ++i) {
        character(output, i, "x");
    }
    require(output.can_queue(1) && !output.can_queue(2), "one queue entry remains");
    require(!output.commit_text(repeated("日", 33)), "a two-chunk batch is refused as a whole");
    require(output.can_queue(1) && sink.events == std::vector<std::string>{"x"},
            "refusal queues and delivers no prefix of the composition");
    output.cancel();
    require(!output.commit_text(repeated("日", 1025)) && sink.events.size() == 1,
            "a composition beyond the bounded queue contract is refused");
    require(output.commit_text(repeated("日", 1024)) && !output.can_queue(1),
            "the maximum composition occupies exactly 32 bounded entries");
}
void long_composition_after_pending_text() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    character(output, 0, "prior");
    const auto text = repeated("日", 33);
    require(output.commit_text(text), "a long composition queues behind prior text");
    sink.done = true;
    output.tick(2);
    require(sink.events == std::vector<std::string>{"prior"},
            "even the first batch chunk waits after prior text's acknowledgement");
    output.tick(2.121);
    require(sink.events == std::vector<std::string>{"prior", repeated("日", 32)},
            "the first chunk follows the earlier request and its settling gap");
}
void long_composition_retry() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    const auto first = repeated("日", 32), second = repeated("月", 32);
    require(output.commit_text(first + second + "水火"), "all chunks are accepted together");
    sink.done = true;
    output.tick(1);
    output.tick(1.121);
    sink.done = true;
    sink.success = false;
    sink.delivered = 5;
    output.tick(2);
    require(output.retry_text() == repeated("月", 27) + "水火",
            "retry owns only the unacknowledged suffix and later chunks");
    output.tick(50);
    require(sink.events == std::vector<std::string>{first, second}, "a batch never retries itself");
    sink.success = true;
    sink.delivered = 0;
    require(output.retry(), "Enter can retry the suffix");
    sink.done = true;
    output.tick(51);
    require(sink.events == std::vector<std::string>{first, second, repeated("月", 27)},
            "the completed first chunk and acknowledged second prefix are not replayed");
    output.tick(51.119);
    require(sink.events.size() == 3, "retry keeps its inter-chunk pace");
    output.tick(51.121);
    require(sink.events.back() == "水火", "the final suffix follows after the settling gap");
    sink.done = true;
    output.tick(52);
    require(!output.text_pending() && !output.retry_available(), "retry finishes with one text owner");
}
void synchronous_composition_refusal() {
    struct Refusal : KeySink {
        unsigned calls{};
        void send(int, int) override {}
        bool commit_text(const std::string&) override {
            ++calls;
            return false;
        }
    };
    {
        Refusal sink;
        OutputController output(sink);
        output.set_enabled(true);
        require(!output.commit_text(repeated("日", 32)) && !output.retry_available(),
                "a short synchronous refusal leaves ownership with its composer");
    }
    Refusal sink;
    OutputController output(sink);
    output.set_enabled(true);
    const auto long_text = repeated("日", 33);
    require(output.commit_text(long_text) && output.retry_text() == long_text,
            "a synchronously refused long batch transfers ownership to the single retry buffer");
    output.tick(0); // Observe the out-of-tick refusal before measuring its settling period.
    require(output.retry() && sink.calls == 1, "an immediate retry queues without bypassing pacing");
    output.tick(.119);
    require(sink.calls == 1, "an explicit retry still waits for the prior failed submission");
    output.tick(.121);
    require(sink.calls == 2 && output.retry_text() == long_text,
            "another refusal retains the entire batch once");
}
void long_composition_cancellation() {
    for (bool disable : {false, true}) {
        Transport sink;
        OutputController output(sink);
        output.set_enabled(true);
        require(output.commit_text(repeated("日", 33)), "a composition starts");
        if (disable) {
            output.set_enabled(false);
        } else {
            output.cancel();
        }
        output.set_enabled(true);
        character(output, 0, "new", .01);
        require(sink.events == std::vector<std::string>{repeated("日", 32)},
                "new input still honors the canceled chunk's temporary-map settling time");
        output.tick(.121);
        require(sink.events.size() == 1,
                "the first fresh tick anchors canceled submission timing rather than expiring it");
        output.tick(.242);
        require(sink.events == std::vector<std::string>{repeated("日", 32), "new"} &&
                    !output.retry_available(),
                "the new target receives no old suffix or old retry");
    }
}
// A change that keeps the target ends holds, not delivery: a held key comes up
// at once, and a composition accepted behind it still arrives in full.
void release_keeps_accepted_output() {
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    output.native_press(1, {KEY_A}, KEY_A, 1);
    require(output.commit_text(repeated("日", 33)), "a long composition is accepted behind a held key");
    require(sink.events == std::vector<std::string>{"30:1"}, "text waits while the key is held");
    output.release_holds();
    require(sink.events == std::vector<std::string>{"30:1", "30:0"}, "the hold ends at once");
    output.tick(1);
    require(sink.events.back() == repeated("日", 32), "the accepted composition still starts");
    sink.done = true;
    output.tick(2);
    output.tick(2.2);
    require(sink.events.back() == "日", "and its last chunk follows");
    sink.done = true;
    output.tick(3);
    output.tick(3.1);
    require(!output.text_pending() && !output.retry_available() && output.failures() == 0 &&
                sink.events.size() == 4,
            "the composition completes without a repeat of the released key");
}
// Another window takes focus while a run of output goes out (R19, R44): the
// rest would reach it, so delivery stops there. The unacknowledged rest is
// kept for a retry, which goes where focus is then; so does a new run.
void focus_change() {
    for (const std::uint32_t moved : {9u, 0u}) {
        Transport sink;
        sink.window = 7;
        OutputController output(sink);
        output.set_enabled(true);
        require(output.commit_text(repeated("a", 40)), "a 40-character composition is accepted");
        require(sink.events == std::vector<std::string>{repeated("a", 32)}, "its first chunk goes out");
        sink.delivered = 5; // five of its characters were acknowledged
        sink.window = moved;
        output.tick(1);
        require(!sink.pending && output.failures() == 1 && output.retry_text() == repeated("a", 35),
                moved ? "a click on another window stops the chunk in flight and keeps the rest"
                      : "focus that is no longer known stops it too");
        sink.done = true;
        output.tick(2);
        output.tick(3);
        require(sink.events.size() == 1, "nothing more goes out unasked");
        sink.window = 9;
        sink.delivered = 0;
        require(output.retry(), "Enter retries the rest");
        sink.done = true;
        output.tick(4);
        output.tick(4.2);
        sink.done = true;
        output.tick(5);
        require(sink.events == std::vector<std::string>{repeated("a", 32), repeated("a", 27),
                                                        repeated("a", 8)} &&
                    !output.text_pending() && output.failures() == 1,
                "the retry belongs to the window focused when Enter was pressed");
    }
    {
        Transport sink;
        sink.window = 7;
        OutputController output(sink);
        output.set_enabled(true);
        character(output, 0, "a");
        sink.done = true;
        output.tick(1);
        sink.window = 9;
        character(output, 0, "b", 1.1);
        sink.done = true;
        output.tick(2);
        require(sink.events == std::vector<std::string>{"a", "b"} && output.failures() == 0,
                "a key typed after the click is for the window clicked");
    }
}
void continued_backspace_stops_on_other_input() {
    struct Compositor : Transport {
        bool compositor_repeats() const override { return true; }
    };
    enum class Action { Tab, Shortcut, Click, Private };
    for (const auto action : {Action::Tab, Action::Shortcut, Action::Click, Action::Private}) {
        Compositor sink;
        OutputController output(sink);
        output.set_enabled(true);
        output.set_swipe_target(output.focus(), false);
        output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 1, key_repeat_gap, true);
        output.set_swipe_target({});
        output.tick(1.05);
        require(sink.events.size() == 4, "two complete taps before interruption");
        switch (action) {
        case Action::Tab:
            output.native_press(1, {KEY_TAB}, KEY_TAB, 1.06);
            output.release(1);
            break;
        case Action::Shortcut:
            output.native_press(1, {KEY_LEFTCTRL, KEY_S}, KEY_S, 1.06);
            break;
        case Action::Click:
            output.cancel_caret_edits();
            break;
        case Action::Private:
            output.keep_direct_keys();
            break;
        }
        const auto before = sink.events.size();
        output.tick(1.10);
        output.tick(1.15);
        output.release(0);
        require(sink.events.size() == before, "no continued deletion at a new caret or under Ctrl");
        output.release(1);
    }
}
void continued_backspace_keeps_original_target() {
    Transport sink;
    sink.window = 7;
    OutputController output(sink);
    output.set_enabled(true);
    output.set_swipe_target(output.focus());
    sink.window = 8; // The target changed between admission and dispatch.
    output.native_press(0, {KEY_BACKSPACE}, KEY_BACKSPACE, 1);
    output.set_swipe_target({});
    output.tick(2);
    output.release(0);
    require(sink.events.empty(), "a continued Backspace cannot start in a different window");
}
// The target finished the front text in the frame another window took
// focus: it arrived in the window before, so it is delivered rather than
// kept and typed again. A whole commit and a finished Unicode entry report
// no acknowledged characters then, and a per-character commit one fewer
// than it has.
// Taps bound to a SteamOS Desktop activation, as a swiped word's deletion:
// once another Desktop window activates, inside the same Gamescope window,
// none of them goes, also after some went.
void taps_bound_to_activation() {
    struct Desktop : Transport {
        std::uint64_t serial{1};
        bool move_on_release{};
        std::uint64_t focus_serial() const override { return serial; }
        void send(int code, int value) override {
            Transport::send(code, value);
            if (move_on_release && value == 0) {
                ++serial;
            }
        }
    } sink;
    sink.slow_keys = true; // each key waits for its result
    OutputController output(sink);
    output.set_enabled(true);
    output.tick(1);
    output.set_swipe_target(output.focus());
    require(output.taps_then_text(KEY_BACKSPACE, 5, {}), "five deletions queued for activation 1");
    output.set_swipe_target({});
    sink.native_done = true;
    output.tick(1.1);
    sink.native_done = true;
    output.tick(1.2);
    const auto sent = std::count(sink.events.begin(), sink.events.end(), std::string("14:1"));
    require(sent >= 1 && sent < 5, "some went in activation 1");
    sink.serial = 2; // another Desktop window activates
    for (int i = 0; i < 10; ++i) {
        sink.native_done = true;
        output.tick(1.3 + i * .1);
    }
    require(std::count(sink.events.begin(), sink.events.end(), std::string("14:1")) == sent,
            "none goes once another Desktop window has the keys");
    // The last release may change focus inside the drain, when only the
    // replacement text remains. It cannot become plain text for Enter to retry.
    output.cancel();
    sink.native_done = false;
    output.set_swipe_target(output.focus());
    require(output.taps_then_text(KEY_BACKSPACE, 1, "new"), "tap and replacement are queued");
    output.set_swipe_target({});
    const auto failures = output.failures();
    sink.move_on_release = true;
    sink.native_done = true;
    output.tick(2.5);
    sink.move_on_release = false;
    require(output.failures() == failures + 1 && !output.retry_available() &&
                std::find(sink.events.begin(), sink.events.end(), "new") == sink.events.end(),
            "the interrupted correction is discarded");

    // Unbound taps are unaffected.
    output.cancel();
    sink.events.clear();
    require(output.taps_then_text(KEY_BACKSPACE, 2, {}), "unbound taps queued");
    for (int i = 0; i < 6; ++i) {
        sink.native_done = true;
        output.tick(3 + i * .1);
    }
    require(std::count(sink.events.begin(), sink.events.end(), std::string("14:1")) == 2,
            "unbound taps go whatever the activation");
}
// Text queued in one SteamOS Desktop window doesn't reach another that
// activates before it goes, inside the same Gamescope window (R450).
void queued_text_stays_in_its_activation() {
    struct Desktop : Transport {
        std::uint64_t serial{1};
        std::uint64_t focus_serial() const override { return serial; }
    } sink;
    sink.window = 7;
    OutputController output(sink);
    output.set_enabled(true);
    output.tick(1);
    character(output, 0, "a");
    require(output.replace_text(1, "helo"), "a correction queued behind it");
    require(output.commit_text(" hello"), "and a word");
    sink.serial = 2; // another Desktop window activates
    sink.done = true;
    output.tick(2);
    require(sink.events == std::vector<std::string>{"a"},
            "nothing queued in the first window reaches the second");
    require(output.failures() == 1, "it waits for Enter's retry instead");
}
// Focus moves as the target acknowledges an entry, within one drain: the
// next entry doesn't go out to the new window (R450).
void focus_moves_during_a_drain() {
    struct Desktop : Transport {
        std::uint64_t serial{1};
        bool move_on_ack{};
        std::uint64_t focus_serial() const override { return serial; }
        bool commit_text(const std::string& value) override {
            const bool acknowledged = pending && done;
            const bool result = Transport::commit_text(value);
            if (acknowledged && move_on_ack) {
                serial = 2; // the activation report arrives with the acknowledgement
            }
            return result;
        }
    } sink;
    sink.window = 7;
    OutputController output(sink);
    output.set_enabled(true);
    output.tick(1);
    character(output, 0, "a");
    require(output.replace_text(1, "helo"), "a correction queued behind it");
    sink.move_on_ack = true;
    sink.done = true;
    output.tick(2);
    require(sink.events == std::vector<std::string>{"a"}, "the correction doesn't reach the new window");
}
void focus_change_after_delivery() {
    for (const auto& [text, acknowledged] :
         {std::pair<std::string, std::size_t>{"ありがとう", 0}, {"hello", 4}}) {
        Transport sink;
        sink.window = 7;
        OutputController output(sink);
        output.set_enabled(true);
        require(output.commit_text(text), "the text goes out");
        sink.delivered = acknowledged;
        sink.done = true; // its result came with this frame's pump
        sink.window = 9;
        output.tick(1);
        require(output.completed() == 1 && output.failures() == 0 && !output.retry_available() &&
                    !output.text_pending() && sink.events == std::vector<std::string>{text},
                acknowledged ? "a finished per-character commit counts as delivered"
                             : "a finished whole commit counts as delivered");
    }
    Transport sink;
    sink.window = 7;
    OutputController output(sink);
    output.set_enabled(true);
    require(output.commit_text(repeated("a", 40)), "a 40-character composition is accepted");
    sink.done = true; // its first chunk finished
    sink.window = 9;
    output.tick(1);
    require(output.completed() == 1 && output.failures() == 1 &&
                output.retry_text() == repeated("a", 8) &&
                sink.events == std::vector<std::string>{repeated("a", 32)},
            "only the chunk not yet sent is kept for a retry");
}
// Whether the retry's first character may already have arrived. Another
// window taking focus between the characters of a commit sent one at a
// time, or before a text went out, leaves none in flight; a character sent
// and not yet acknowledged, or one that timed out, may have arrived.
void retry_uncertainty() {
    for (const bool between : {true, false}) {
        Transport sink;
        sink.window = 7;
        OutputController output(sink);
        output.set_enabled(true);
        require(output.commit_text("hello"), "a word goes out one character at a time");
        sink.delivered = 2;
        sink.between = between;
        sink.window = 9;
        output.tick(1);
        require(output.retry_text() == "llo" && output.retry_uncertain() == !between,
                between ? "stopped between characters: none may have arrived"
                        : "stopped with a character in flight: it may have arrived");
    }
    {
        Transport sink;
        sink.window = 7;
        OutputController output(sink);
        output.set_enabled(true);
        require(output.commit_text(repeated("a", 40)), "a 40-character composition is accepted");
        sink.done = true;
        sink.window = 9;
        output.tick(1);
        require(output.retry_text() == repeated("a", 8) && !output.retry_uncertain(),
                "a chunk that never went out cannot have arrived");
    }
    {
        Transport sink;
        OutputController output(sink);
        output.set_enabled(true);
        require(output.commit_text("hello"), "a word goes out");
        sink.delivered = 2;
        sink.done = true;
        sink.success = false; // its acknowledgement did not come in time
        output.tick(1);
        require(output.retry_text() == "llo" && output.retry_uncertain(),
                "a character that timed out may still have arrived");
    }
    {
        Transport sink;
        OutputController output(sink);
        output.set_enabled(true);
        require(output.commit_text("first") && output.commit_text("second"), "two words queued");
        sink.done = true;
        sink.refuse = true;
        output.tick(1);
        require(output.retry_text() == "second" && !output.retry_uncertain(),
                "a word refused before it went out cannot have arrived");
    }
}
void out_of_tick_composition_clock() {
    struct Immediate : KeySink {
        std::vector<std::string> events;
        void send(int code, int value) override {
            events.push_back(std::to_string(code) + ":" + std::to_string(value));
        }
        bool commit_text(const std::string& value) override {
            events.push_back(value);
            return true;
        }
    };
    const auto first = repeated("日", 32), text = first + "月";
    {
        Immediate sink;
        OutputController output(sink);
        output.set_enabled(true);
        output.tick(0);
        require(output.commit_text(text), "a synchronous batch starts outside tick");
        require(sink.events == std::vector<std::string>{first}, "only its first chunk starts");
        output.tick(10); // Its real submission may have been just before this new frame.
        require(sink.events == std::vector<std::string>{first},
                "a stale prior clock cannot expire a new synchronous chunk's settling gap");
        output.tick(10.119);
        require(sink.events.size() == 1, "the gap starts at a fresh clock observation");
        output.tick(10.121);
        require(sink.events == std::vector<std::string>{first, "月"},
                "the second chunk follows the anchored settling deadline");
    }
    {
        Immediate sink;
        OutputController output(sink);
        output.set_enabled(true);
        output.tick(0);
        require(output.commit_text("prior"), "ordinary text completes outside tick");
        require(output.admit(false, 10), "a later IME press supplies a newer admission timestamp");
        require(output.commit_text(text), "the composition queues after the ordinary text");
        require(sink.events == std::vector<std::string>{"prior"},
                "a later admission clock cannot backdate an earlier unanchored completion");
        output.tick(20);
        output.tick(20.119);
        require(sink.events == std::vector<std::string>{"prior"},
                "the first paced chunk waits after the fresh observation");
        output.tick(20.121);
        require(sink.events == std::vector<std::string>{"prior", first},
                "the long composition starts after that anchored gap");
    }
    {
        Immediate sink;
        OutputController output(sink);
        output.set_enabled(true);
        output.tick(0);
        require(output.commit_text(text), "a batch starts before a context cancellation");
        output.cancel();
        output.native_press(0, {KEY_C}, KEY_C, 10);
        output.release(0);
        require(sink.events == std::vector<std::string>{first},
                "cancellation keeps unanchored map timing without keeping old text");
        output.tick(20);
        output.tick(20.119);
        require(sink.events.size() == 1, "new target input waits for the old map's anchored gap");
        output.tick(20.121);
        require(sink.events == std::vector<std::string>{first, "46:1", "46:0"},
                "only fresh target input follows the gap, balanced and without the old suffix");
    }
}
void cancellation() {
    for (bool disable : {false, true}) {
        Transport sink;
        OutputController output(sink);
        output.set_enabled(true);
        character(output, 0, "a");
        character(output, 1, "b");
        output.native_press(2, {KEY_ENTER}, KEY_ENTER, 1);
        if (disable) {
            output.set_enabled(false);
        } else {
            output.cancel(); // Same operation used for request/route changes.
        }
        sink.done = true;
        output.tick(2);
        require(sink.events == std::vector<std::string>{"a"},
                "disable or target cancellation discards all undelivered work");
        output.set_enabled(true);
        character(output, 3, "new");
        require(sink.events == std::vector<std::string>{"a", "new"},
                "new target receives only newly accepted input");
    }
}
} // namespace
// A streaming client, such as Moonlight, reads a key pressed again at once
// as its repeat and drops it, so taps go a little apart. Its computer types
// pastes itself, so mixed text goes a character at a time.
void stream_client() {
    struct Stream : Transport {
        bool stream_focused() const override { return true; }
    } sink;
    OutputController output(sink);
    output.set_enabled(true);
    output.tick(1);
    require(output.taps_then_text(KEY_BACKSPACE, 3, "Wood"), "a word's replacement is queued");
    require(sink.events == std::vector<std::string>{"14:1", "14:0"}, "one Backspace at first");
    output.tick(1.01);
    require(sink.events.size() == 2, "the next waits for the gap");
    output.tick(1.03);
    require(sink.events.size() == 4, "then follows");
    output.tick(1.06);
    require(sink.events ==
                std::vector<std::string>{"14:1", "14:0", "14:1", "14:0", "14:1", "14:0", "Wood"},
            "the third, then the word, which is ASCII and goes whole");
    sink.done = true;
    output.tick(1.1);
    require(output.commit_text("aé"), "mixed text is queued");
    require(sink.events.back() == "a", "its first character goes alone");
    sink.done = true;
    output.tick(1.2);
    require(sink.events.back() == "é", "then the next");
    sink.done = true;
    output.tick(1.3);
    require(!output.text_pending() && sink.events.size() == 9, "and that's all");
    // Deleting a swiped word: the taps alone, spaced as before, and no text.
    require(output.taps_then_text(KEY_BACKSPACE, 2, {}), "taps without text are queued");
    output.tick(1.4);
    output.tick(1.45);
    require(sink.events.size() == 13 && sink.events.back() == "14:0" && !output.text_pending(),
            "two Backspaces go, and nothing after them");
    require(!output.taps_then_text(KEY_BACKSPACE, 0, {}), "nothing at all is refused");
    // Another window taking the keys between its characters keeps only the
    // rest for a retry: what went before is in the first window.
    sink.window = 7;
    output.tick(2);
    require(output.commit_text("aéb"), "more mixed text");
    sink.done = true;
    output.tick(2.1);
    require(sink.events.back() == "é", "two of its characters are on their way");
    sink.done = true;
    sink.window = 8;
    output.tick(2.2);
    require(output.failures() == 1 && output.retry_text() == "b" && !output.retry_uncertain(),
            "only the third is kept, certainly not sent");
}
// A transport failure or focus change must not retain private text for a
// later public field's Enter retry (R468).
void private_keys_do_not_enter_retry() {
    for (const bool moved : {false, true}) {
        Transport sink;
        sink.window = 7;
        OutputController output(sink);
        output.set_enabled(true);
        output.set_private_text(true);
        require(output.commit_key_text("é"), "private key is submitted");
        output.set_private_text(false);
        sink.done = !moved;
        sink.success = false;
        if (moved) {
            ++sink.window;
        }
        output.tick(1);
        require(!output.retry_available() && !output.text_pending(),
                "failed private input is never kept for Enter in a public field");
        sink.success = true;
        require(output.admit(true) && output.commit_key_text("x"),
                "a refused private key cannot strand subsequent ordinary input");
        sink.done = true;
        output.tick(2);
        require(sink.events == std::vector<std::string>{"é", "x"},
                "the new direct key is delivered without replaying private text");
    }
}
// A hint may precede a submitted space's eventual rejection (R466). Its
// identity stays intact, but its later retry follows the current policy.
void automatic_spaces_after_late_failure() {
    for (const int kind : {0, 1, 2}) {
        Transport sink;
        OutputController output(sink);
        output.set_enabled(true);
        if (kind == 0) {
            require(output.commit_swipe_text(" hello", true), "a prefixed word starts");
        } else if (kind == 1) {
            require(output.spaced_text("1", {}, 1, output.focus()), "a separate automatic space starts");
        } else {
            require(output.commit_key_text(" ") && output.commit_key_text("1"),
                    "an explicit space starts");
        }
        const auto submitted = sink.text;
        output.set_automatic_spaces(false);
        require(sink.text == submitted && sink.pending,
                "the submitted identity cannot change before its result is consumed");
        sink.done = true;
        sink.success = false;
        output.tick(2);
        require(output.retry_text() == (kind == 0   ? "hello"
                                        : kind == 1 ? "1"
                                                    : " 1"),
                "a late failure removes generated spaces and preserves explicit ones");
        sink.success = true;
        require(output.retry(), "the remaining text has one explicit retry");
        for (int i = 0; i < 3; ++i) {
            sink.done = true;
            output.tick(3 + i);
        }
        require(!output.retry_available() && !output.text_pending(), "the retry finishes once");
        output.set_automatic_spaces(true);
        require(output.commit_swipe_text(" next", true) && sink.events.back() == " next",
                "ordinary text fields allow generated spaces again");
    }
}
void private_hint_during_streamed_swipe() {
    struct Stream : Transport {
        bool stream_focused() const override { return true; }
    };
    enum class Result { Acknowledged, FailedBeforeHint, FailedAfterHint };
    for (const auto result : {Result::Acknowledged, Result::FailedBeforeHint, Result::FailedAfterHint}) {
        Stream sink;
        OutputController output(sink);
        output.set_enabled(true);
        output.set_swipe_target(output.focus());
        require(output.commit_text("héllo"), "stream accepts first character");
        output.set_swipe_target({});
        require(output.spaced_text("1", {}, 1, output.focus()), "ordinary digit queued with its space");
        require(sink.events == std::vector<std::string>{"h"}, "only h has been submitted");
        if (result != Result::FailedBeforeHint) {
            output.keep_direct_keys();
        }
        sink.done = true;
        sink.success = result == Result::Acknowledged;
        output.tick(2);
        if (result == Result::FailedBeforeHint) {
            require(output.retry_text() == "héllo 1", "the normal retry kept the unsent text");
            output.keep_direct_keys();
        }
        if (!sink.success) {
            require(output.retry_text() == "1" && !output.retry_uncertain(),
                    "the retry keeps only the unsent, typed digit");
            sink.success = true;
            require(output.retry(), "the digit can be retried");
        }
        sink.done = true;
        output.tick(3);
        require(sink.events == std::vector<std::string>{"h", "1"} && !output.retry_available() &&
                    !output.text_pending(),
                "the unsent suffix and space stayed out of the field");
    }
}
// A modifier kept down by a direct hold (a lock, KeyboardState::hold_down)
// comes up for text instead of holding it back; a key a hand holds still
// makes text wait (R280).
void text_lifts_modifier_holds() {
    struct Immediate : Transport {
        bool commit_text(const std::string& value) override {
            events.push_back(value);
            return true;
        }
    } sink;
    OutputController output(sink);
    output.set_enabled(true);
    output.tick(1);
    output.send(KEY_LEFTALT, 1);
    require(output.holds(KEY_LEFTALT), "the hold is down");
    require(output.commit_text("hi"), "text is accepted");
    require(sink.events == std::vector<std::string>{"56:1", "56:0", "hi"} && !output.holds(KEY_LEFTALT),
            "Alt comes up, then the text goes");
    output.native_press(1, {KEY_A}, KEY_A, 1.1);
    require(output.commit_text("x"), "more text is accepted");
    require(sink.events.back() == "30:1", "it waits while a hand holds A");
    output.release(1);
    output.tick(1.2);
    require(sink.events.back() == "x", "and goes once A is up");
}
// A direct hold let go before it was delivered is dropped, so the modifier
// never taps alone ahead of the chord that used it (R281).
void early_release_drops_direct_hold() {
    struct Stream : Transport {
        bool stream_focused() const override { return true; }
    } sink;
    OutputController output(sink);
    output.set_enabled(true);
    output.tick(1);
    output.native_press(9, {KEY_A}, 0, 1);
    output.release(9);
    sink.events.clear();
    output.send(KEY_LEFTMETA, 1); // Within the stream's gap: still queued.
    output.native_press(1, {KEY_LEFTMETA, KEY_E}, KEY_E, 1.005);
    output.release(1);
    output.send(KEY_LEFTMETA, 0);
    output.tick(1.05);
    require(sink.events == std::vector<std::string>{"125:1", "18:1", "18:0", "125:0"},
            "only the chord's own Super press and release reach the target");
}
// release_holds() (every key let up, as for Settings or a summon) drops an
// undelivered direct hold too, so Super never taps alone ahead of Super+E (R288).
void release_holds_drops_direct_hold() {
    struct Stream : Transport {
        bool stream_focused() const override { return true; }
    } sink;
    OutputController output(sink);
    output.set_enabled(true);
    output.tick(1);
    output.native_press(9, {KEY_A}, 0, 1);
    output.release(9);
    sink.events.clear();
    output.send(KEY_LEFTMETA, 1); // Within the stream's gap: still queued.
    output.native_press(1, {KEY_LEFTMETA, KEY_E}, KEY_E, 1.005);
    output.release(1);
    output.release_holds();
    output.tick(1.05);
    require(sink.events == std::vector<std::string>{"125:1", "18:1", "18:0", "125:0"},
            "after release_holds only the chord's own Super press and release reach the target");
}
void cursor_dependent_delivery_cancellation() {
    for (bool replacement : {false, true}) {
        struct Receiver : Transport {
            int finishes{};
            void finish_delivery() override { ++finishes; }
        } sink;
        OutputController output(sink);
        output.set_enabled(true);
        output.set_swipe_target(OutputFocus{});
        if (replacement) {
            require(output.replace_text(5, "help"), "replacement was admitted");
        } else {
            require(output.commit_swipe_text("hello", false), "swiped text was admitted");
        }
        output.set_swipe_target({});
        require(output.commit_key_text("z"), "independent key was admitted");
        require(output.caret_edits_pending(), "submitted edit keeps the off-key watch alive");
        output.cancel_caret_edits();
        require(sink.finishes == 1 && output.caret_edits_pending(),
                "only the submitted request is finished and still owned");
        sink.done = true;
        output.tick(1);
        require(sink.events.back() == "z" && !output.caret_edits_pending(),
                "collecting an edit result preserves later deliberate input and ends the watch");
        sink.done = true;
        output.tick(2);
        require(!output.text_pending() && !output.retry_available(), "no cleanup or retry is sent");
    }
    Transport sink;
    OutputController output(sink);
    output.set_enabled(true);
    require(output.commit_key_text("h"), "prefix admitted");
    require(output.commit_completion_text("ello ", {}, true), "completion admitted");
    output.cancel_caret_edits();
    sink.done = true;
    output.tick(1);
    require(sink.events == std::vector<std::string>{"h"},
            "an unsent completion and generated space are discarded without deleting its prefix");
    for (bool success : {false, true}) {
        Transport native;
        native.slow_keys = true;
        OutputController keys(native);
        keys.set_enabled(true);
        keys.set_swipe_target(OutputFocus{});
        require(keys.taps_then_text(KEY_BACKSPACE, 3, "word"), "caret edit admitted");
        keys.set_swipe_target({});
        require(keys.tap({KEY_TAB}), "independent native key admitted");
        require(keys.commit_key_text("z"), "independent text admitted");
        keys.cancel_caret_edits();
        native.native_success = success;
        native.native_done = true;
        keys.tick(1);
        require(native.events == std::vector<std::string>{"14:1", "14:0", "15:1"},
                "a canceled edit's final ack releases its Backspace and preserves the queued Tab");
        native.native_done = native.native_success = true;
        keys.tick(2);
        require(native.events.back() == "z" && !keys.retry_available(),
                "a late edit failure creates no retry and preserves independent text");
    }
    Transport failed;
    OutputController retry(failed);
    retry.set_enabled(true);
    retry.set_swipe_target(OutputFocus{1, 0});
    failed.window = 1;
    require(retry.commit_swipe_text(" hello", true), "standalone swipe admitted");
    retry.set_swipe_target({});
    failed.done = true;
    failed.success = false;
    retry.tick(1);
    require(retry.retry_available(), "a refused standalone word is offered for explicit retry");
    retry.cancel_caret_edits();
    failed.window = 2;
    failed.success = true;
    require(retry.retry(), "a cursor click preserves the explicit standalone-text retry");
    require(failed.events.back() == "hello", "the retry chooses the new destination without a space");
}
int main() {
    try {
        text_lifts_modifier_holds();
        early_release_drops_direct_hold();
        release_holds_drops_direct_hold();
        queued_companion_chord();
        ordering();
        stream_client();
        failure_and_retry();
        partial_retry();
        stale_delivery_count();
        ambiguous_replacement();
        held_keys();
        blocked_repeat_can_still_be_released();
        held_repeats_keep_press_focus();
        completion_suffix_keeps_prefix_focus();
        completion_automatic_space_ownership();
        completion_synchronous_refusal_ownership();
        released_repeat_keeps_other_modifier_holds();
        release_and_capacity();
        modifier_snapshot();
        native_acknowledgement();
        delayed_admission_clock();
        composition_ownership();
        long_composition();
        long_composition_capacity();
        long_composition_after_pending_text();
        long_composition_retry();
        synchronous_composition_refusal();
        long_composition_cancellation();
        release_keeps_accepted_output();
        focus_change();
        focus_change_after_delivery();
        taps_bound_to_activation();
        continued_backspace_keeps_original_target();
        continued_backspace_stops_on_other_input();
        private_keys_do_not_enter_retry();
        automatic_spaces_after_late_failure();
        private_hint_during_streamed_swipe();
        queued_text_stays_in_its_activation();
        focus_moves_during_a_drain();
        retry_uncertainty();
        out_of_tick_composition_clock();
        cancellation();
        cursor_dependent_delivery_cancellation();
        std::cout << "Ordered output, retries, cancellation, bounds and held-key cleanup passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
