#include "framekeyboard/output.hpp"

#include <algorithm>
#include <exception>
#include <glib.h>
#include <linux/input-event-codes.h>
#include <utility>

namespace framekeyboard {
namespace {
constexpr auto waiting_status = "output.waiting-for-delivery";
// Gamescope resets its temporary keymap after 100 ms idle. Count from the
// previous result, with some headroom, rather than queueing a burst of maps.
constexpr double composition_gap = .12;
} // namespace
OutputController::OutputController(KeySink& target) : target_(target) {
    target_.set_text_guard([this] {
        if (queue_.empty()) {
            return false;
        }
        const auto current = focus();
        const auto& entry = queue_.front();
        return (!window_ || current == OutputFocus{window_, focus_}) &&
               (!entry->swipe_target || *entry->swipe_target == current);
    });
}
OutputController::~OutputController() {
    try {
        cancel();
    } catch (...) {
    }
    target_.set_text_guard({}); // The transport must never retain this queue after teardown.
    target_.set_private_text(false);
}
void OutputController::end_swipe_holds(const Entry* keep) {
    // A new action may move the caret within this window or put Ctrl down
    // before the next Backspace. Retire the continuation before dispatch.
    for (auto it = active_.begin(); it != active_.end();) {
        const auto& held = *it->second;
        const auto pointer = it++->first;
        if (&held != keep && held.swipe_target && held.repeat_code == KEY_BACKSPACE) {
            release(pointer);
        }
    }
}
void OutputController::note_queued(Entry& entry, bool count, std::shared_ptr<Receipt> receipt) {
    if (!entry.codes.empty() && target_.stream_session_target()) {
        // A chord can wait behind asynchronous text while an updated PC
        // layout arrives. Do not label its old positions with the new map.
        entry.companion_layout = target_.key_layout(entry.codes.back());
    }
    if (!entry.repeat) {
        end_swipe_holds(&entry);
    }
    if (count) {
        ++queued_;
    }
    entry.receipt = receipt ? std::move(receipt) : receipt_capture_;
    if (entry.receipt) {
        ++entry.receipt->pending;
    }
}
bool OutputController::reject_receipt() {
    if (receipt_capture_) {
        receipt_capture_->invalid = true;
    }
    return false;
}
void OutputController::retire_receipt(Entry& entry, bool invalid) {
    if (auto receipt = std::exchange(entry.receipt, {})) {
        receipt->invalid |= invalid;
        --receipt->pending;
    }
}
void OutputController::status(UiText message) {
    if (status_ != message) {
        status_ = std::move(message);
        status_changed_ = true;
    }
}
std::optional<UiText> OutputController::take_status() {
    if (std::exchange(status_changed_, false)) {
        return status_;
    }
    return {};
}
bool OutputController::admit(bool produces_output, double now) {
    now_ = now;
    if (!produces_output || !enabled_) {
        return true;
    }
    drain();
    if (failed_ && retry_.empty()) {
        failed_ = false; // A new deliberate press can follow a discarded native action.
    }
    if (failed_) {
        status(ui("output.not-sent-later-discarded"));
        return false;
    }
    // A canceled request may still have a Wayland sync outstanding. It has no
    // owned result to consume or retry; keep B12/B14's explicit rejection.
    if (queue_.empty() && target_.output_blocked()) {
        status(ui(waiting_status));
        return false;
    }
    if (queue_.size() >= capacity || active_.size() >= capacity) {
        status(ui("output.queue-full"));
        return false;
    }
    return true;
}
void OutputController::set_enabled(bool value) {
    if (enabled_ && !value) {
        cancel();
    }
    enabled_ = value;
}
void OutputController::send(int code, int value) {
    if (value == 0) {
        if (auto held = direct_.find(code); held != direct_.end()) {
            release_direct(held);
        }
    } else if (value == 1 && enabled_ && !direct_.contains(code) && admit(true)) {
        auto entry = std::make_shared<Entry>();
        entry->codes = {code};
        entry->held = true;
        entry->origin = Origin::DirectKey;
        direct_[code] = entry;
        queue_.push_back(entry);
        note_queued(*entry);
        drain();
    }
}
void OutputController::native_press(unsigned pointer, const std::vector<int>& codes, int repeat_code,
                                    double now, double first_repeat, bool stream_paced) {
    now_ = now;
    // After a failure nothing is queued until the next admit(): a chord
    // queued now, behind a direct hold that just failed (a modifier refused
    // by a Steam field), would fail again later and drop the keys after it.
    if (codes.empty()) {
        return; // A local text press owns no native chord.
    }
    if (!enabled_ || failed_) {
        reject_receipt();
        return;
    }
    auto entry = std::make_shared<Entry>();
    entry->codes = codes;
    entry->repeat_code = repeat_code;
    entry->first_repeat = first_repeat;
    entry->stream_paced = stream_paced;
    entry->swipe_target = swipe_target_;
    entry->hold_target = swipe_target_ ? *swipe_target_ : focus();
    // A fresh physical hold here would start the compositor's delay a second
    // time. Keep the logical hold, but send a down/up pair at each repeat.
    entry->repeat_as_taps =
        swipe_target_ && repeat_code == KEY_BACKSPACE && target_.compositor_repeats();
    entry->held = true;
    entry->origin = Origin::DirectKey;
    active_[pointer] = entry;
    queue_.push_back(entry);
    note_queued(*entry);
    drain();
}
bool OutputController::sendable(const std::string& text) {
    return text.find('\0') == std::string::npos &&
           g_utf8_validate(text.c_str(), static_cast<gssize>(text.size()), nullptr) &&
           static_cast<std::size_t>(g_utf8_strlen(text.c_str(), -1)) <= commit_limit;
}
bool OutputController::taps_then_text(int code, std::size_t count, const std::string& text) {
    // Without text it is only the taps, as for deleting a swiped word.
    const std::size_t entries = count + (text.empty() ? 0 : 1);
    if (!enabled_ || failed_ || entries == 0 || (!text.empty() && !sendable(text)) ||
        queue_.size() + entries > capacity) {
        return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
        auto entry = std::make_shared<Entry>();
        entry->codes = {code}; // Not held: released as soon as it is delivered.
        entry->swipe_target = swipe_target_;
        mark_caret_edit(*entry);
        queue_.push_back(entry);
        note_queued(*entry);
    }
    if (text.empty()) {
        drain();
        return true;
    }
    auto entry = std::make_shared<Entry>();
    // Once the taps are gone, their replacement text still belongs to that edit.
    entry->origin = count ? Origin::Replacement : Origin::Generated;
    return enqueue_text(text, entry); // Drains the whole sequence.
}
bool OutputController::tap(const std::vector<int>& codes, std::function<bool(bool)> still_valid,
                           std::shared_ptr<Receipt> shortcut) {
    if (!enabled_ || failed_ || codes.empty() || queue_.size() >= capacity) {
        return false;
    }
    auto entry = std::make_shared<Entry>();
    if (shortcut && target_.acknowledges_shortcuts()) {
        entry->origin = Origin::CompanionShortcut;
        entry->hold_target = focus();
    }
    entry->still_valid = std::move(still_valid);
    entry->codes = codes; // Not held: released as soon as all are delivered.
    entry->swipe_target = swipe_target_;
    mark_caret_edit(*entry);
    queue_.push_back(entry);
    note_queued(*entry, true, std::move(shortcut));
    drain();
    return true;
}
void OutputController::cancel_tap(const std::shared_ptr<Receipt>& receipt) {
    if (!receipt || !receipt->pending) {
        return;
    }
    const auto it = std::find_if(queue_.begin(), queue_.end(), [&](const auto& entry) {
        return entry->still_valid && entry->receipt == receipt;
    });
    if (it == queue_.end()) {
        return;
    }
    auto entry = *it;
    queue_.erase(it);
    if (entry->waiting) {
        target_.cancel_delivery(); // Only the front entry can have an outstanding down.
    }
    release_codes(*entry);
    retire_receipt(*entry);
    if (queue_.empty()) {
        window_ = 0;
    }
}

bool OutputController::enqueue_text(const std::string& text, const std::shared_ptr<Entry>& entry) {
    if (text.empty()) {
        return true;
    }
    if (!enabled_) {
        return reject_receipt(); // No target: the app shakes Focus mode's icon instead
                                 // (App::refuse_without_target).
    }
    if (failed_ || queue_.size() >= capacity || !sendable(text)) {
        if (receipt_capture_) {
            receipt_capture_->invalid = true;
        }
        status(ui("output.not-queued"));
        return reject_receipt();
    }
    entry->text = text;
    entry->private_text |= private_text_;
    if (!entry->swipe_target) {
        entry->swipe_target = swipe_target_;
    }
    mark_caret_edit(*entry);
    queue_.push_back(entry);
    note_queued(*entry);
    drain();
    return true; // Ownership transferred, including to the failure retry buffer.
}
bool OutputController::spaced_text(const std::string& text, std::optional<unsigned> press, double now,
                                   OutputFocus space_focus) {
    now_ = now;
    if (!automatic_spaces_allowed_) {
        return press ? text_press(*press, text, now) : commit_key_text(text);
    }
    if (failed_) {
        return reject_receipt();
    }
    if (queue_.empty() && target_.output_blocked()) {
        status(ui(waiting_status));
        return reject_receipt();
    }
    if (!enabled_) {
        return reject_receipt();
    }
    if (queue_.size() + 2 > capacity || !sendable(text)) {
        status(ui("output.not-queued"));
        return reject_receipt();
    }
    // Queued without draining, so the text is behind it before the space goes.
    auto space = std::make_shared<Entry>();
    space->text = " ";
    space->automatic_space = true;
    space->private_text = private_text_;
    space->swipe_target = space_focus;
    mark_caret_edit(*space);
    queue_.push_back(space);
    note_queued(*space);
    if (press) {
        return text_press(*press, text, now);
    }
    auto key = std::make_shared<Entry>();
    key->origin = Origin::DirectKey;
    return enqueue_text(text, key);
}
bool OutputController::text_press(unsigned pointer, const std::string& text, double now) {
    now_ = now;
    auto entry = std::make_shared<Entry>();
    entry->held = true;
    entry->hold_target = focus();
    entry->origin = Origin::DirectKey;
    if (!text.empty() && enabled_) {
        active_[pointer] = entry;
    }
    return enqueue_text(text, entry);
}
bool OutputController::replace_text(std::size_t delete_before, const std::string& text) {
    if (failed_ || (queue_.empty() && target_.output_blocked())) {
        return reject_receipt();
    }
    auto entry = std::make_shared<Entry>();
    entry->origin = delete_before ? Origin::Replacement : Origin::Generated;
    entry->delete_before = delete_before;
    return enqueue_text(text, entry);
}
bool OutputController::commit_completion_text(const std::string& text, OutputFocus destination,
                                              bool automatic_suffix) {
    return commit(text, Origin::Completion, false, destination, automatic_suffix);
}
bool OutputController::commit(const std::string& text, Origin origin, bool automatic_prefix,
                              std::optional<OutputFocus> destination, bool automatic_suffix) {
    if (automatic_prefix && !automatic_spaces_allowed_ && text.starts_with(' ')) {
        return commit(text.substr(1), origin, false, destination, automatic_suffix);
    }
    if (failed_) {
        return reject_receipt();
    }
    if (queue_.empty() && target_.output_blocked()) {
        status(ui(waiting_status));
        return reject_receipt();
    }
    if (text.size() > max_commit_codepoints * 4 || text.find('\0') != std::string::npos ||
        !g_utf8_validate(text.c_str(), static_cast<gssize>(text.size()), nullptr)) {
        status(ui("output.not-queued"));
        return reject_receipt();
    }
    const auto count = static_cast<std::size_t>(g_utf8_strlen(text.c_str(), -1));
    const bool suffix_space = automatic_suffix && text.ends_with(' ');
    const bool idle = queue_.empty();
    const auto completed = completed_;
    bool accepted{};
    if (count > commit_limit || suffix_space) {
        const auto characters = count - suffix_space;
        const auto chunks =
            (characters + commit_limit - 1) / commit_limit + (suffix_space && automatic_spaces_allowed_);
        if (count > max_commit_codepoints || !can_queue(chunks)) {
            status(ui("output.not-queued"));
            return reject_receipt();
        }
        // Build the complete sequence before changing ownership or draining it.
        // A generated suffix-space stays removable while the text before it is paced.
        auto pending = queue_;
        const char* start = text.c_str();
        for (std::size_t left = characters; left > 0;) {
            const auto size = std::min(commit_limit, left);
            const char* end = g_utf8_offset_to_pointer(start, static_cast<glong>(size));
            auto entry = std::make_shared<Entry>();
            entry->origin = origin;
            entry->private_text = private_text_;
            entry->automatic_space = automatic_prefix && start == text.c_str() && text.front() == ' ';
            entry->text.assign(start, end);
            entry->paced = count > commit_limit;
            entry->swipe_target = destination ? destination : swipe_target_;
            mark_caret_edit(*entry);
            note_queued(*entry, false);
            pending.push_back(std::move(entry));
            start = end;
            left -= size;
        }
        if (suffix_space && automatic_spaces_allowed_) {
            auto space = std::make_shared<Entry>();
            space->text = " ";
            space->origin = origin;
            space->private_text = private_text_;
            space->swipe_target = destination;
            mark_caret_edit(*space);
            space->automatic_space = true;
            space->paced = count > commit_limit;
            note_queued(*space, false);
            pending.push_back(std::move(space));
        }
        queue_.swap(pending);
        if (suffix_space) {
            queued_ += chunks;
        }
        drain();
        accepted = true;
    } else {
        auto entry = std::make_shared<Entry>();
        entry->origin = origin;
        entry->swipe_target = destination;
        entry->automatic_space = automatic_prefix && text.starts_with(' ');
        accepted = enqueue_text(text, entry);
    }
    if (accepted && idle && count <= commit_limit && failed_ && completed_ == completed &&
        retry_text() ==
            (suffix_space && !automatic_spaces_allowed_ ? text.substr(0, text.size() - 1) : text)) {
        // A synchronous short preedit or completion refusal transfers nothing.
        // If the suffix arrived first, only its space is owned by the retry queue.
        for (auto& entry : retry_) {
            retire_receipt(*entry);
        }
        retry_.clear();
        failed_ = false;
        status_ = {};
        status_changed_ = false;
        return reject_receipt();
    }
    // An admitted long batch owns its retry even if the first chunk was refused.
    return accepted;
}
std::optional<OutputController::TextProgress>
OutputController::pending_text_progress(const std::string& text) const {
    if (queue_.size() != 1 || queue_.front()->text != text || text.empty()) {
        return {};
    }
    const auto& entry = *queue_.front();
    // While waiting for submission the sink may still report the previous commit.
    TextProgress progress{entry.done_characters, false, entry.per_character};
    if (entry.submitted) {
        progress.delivered += target_.delivered_characters();
        progress.uncertain = target_.character_in_flight();
    }
    return progress;
}

std::string OutputController::retry_text() const {
    std::string text;
    for (const auto& entry : retry_) {
        text += entry->text;
    }
    return text;
}
bool OutputController::retry() {
    if (!enabled_ || retry_.empty()) {
        return false;
    }
    if (target_.output_blocked()) {
        status(ui(waiting_status));
        return false;
    }
    const auto destination = focus();
    std::erase_if(retry_, [&](const auto& entry) {
        if (entry->origin == Origin::Completion && entry->swipe_target != destination) {
            retire_receipt(*entry);
            return true;
        }
        return false;
    });
    failed_ = false;
    if (retry_.empty()) {
        status(ui("output.input-not-sent"));
        return false;
    }
    // Enter chooses a new destination for independent text, never a suffix
    // whose prefix belongs to another window.
    for (auto& entry : retry_) {
        if (entry->receipt && entry->receipt->destination != destination) {
            entry->receipt->invalid = true;
        }
        if (entry->swipe_target && entry->origin != Origin::Completion) {
            entry->swipe_target = destination;
        }
    }
    queue_ = std::move(retry_);
    retry_.clear();
    drain();
    return !failed_;
}
void OutputController::release_codes(Entry& entry, std::optional<int> only) {
    for (auto it = entry.acquired.rbegin(); it != entry.acquired.rend(); ++it) {
        const int code = *it;
        if (only && code != *only) {
            continue;
        }
        if (auto held = delivered_.find(code); held != delivered_.end()) {
            if (--held->second == 0) {
                delivered_.erase(held);
                target_.deliver_key(code, 0);
            }
        }
    }
    if (only) {
        std::erase(entry.acquired, *only);
    } else {
        entry.acquired.clear();
    }
}
void OutputController::release(unsigned pointer) {
    if (auto found = active_.find(pointer); found != active_.end()) {
        auto& entry = *found->second;
        entry.held = false;
        // A release never needs queue capacity or waits behind unrelated text.
        release_codes(entry);
        active_.erase(found);
    }
}
std::map<int, std::shared_ptr<OutputController::Entry>>::iterator
OutputController::release_direct(std::map<int, std::shared_ptr<Entry>>::iterator held) {
    auto entry = held->second;
    const auto next = direct_.erase(held);
    entry->held = false;
    if (!entry->started) {
        // Not delivered yet: dropped, so a modifier let go at once never taps
        // alone ahead of the chord that used it (a lone Super opens menus).
        std::erase(queue_, entry);
        retire_receipt(*entry);
        return next;
    }
    release_codes(*entry);
    return next;
}
void OutputController::lift_modifier_holds() {
    for (auto held = direct_.begin(); held != direct_.end();) {
        held =
            is_modifier(held->first) && held->second->started ? release_direct(held) : std::next(held);
    }
}
void OutputController::release_modifier(int code) {
    for (auto& [pointer, entry] : active_) {
        (void)pointer;
        entry->released_modifiers.insert(code);
        release_codes(*entry, code);
    }
}
void OutputController::retire_moved_holds() {
    for (auto held = active_.begin(); held != active_.end();) {
        const auto pointer = held->first;
        const auto destination = held->second->hold_target;
        ++held;
        if (focus() != destination) {
            release(pointer); // Acquired codes retain their shared-reference release accounting.
        }
    }
}
void OutputController::drop_holds() {
    for (auto& [pointer, entry] : active_) {
        (void)pointer;
        entry->held = false;
    }
    active_.clear();
    for (auto& [code, entry] : direct_) {
        (void)code;
        entry->held = false;
    }
    direct_.clear();
    // Non-modifiers before modifiers. Attempt every release even if one fails.
    std::exception_ptr error;
    for (bool modifiers : {false, true}) {
        for (const auto& [code, count] : delivered_) {
            (void)count;
            if (is_modifier(code) != modifiers) {
                continue;
            }
            try {
                target_.deliver_key(code, 0);
            } catch (...) {
                error = std::current_exception();
            }
        }
    }
    delivered_.clear();
    if (error) {
        std::rethrow_exception(error);
    }
}
void OutputController::release_holds() {
    std::exception_ptr error;
    auto attempt = [&](auto&& release) {
        try {
            release();
        } catch (...) {
            error = error ? error : std::current_exception();
        }
    };
    // Attempt every release even if one fails. Queued repeats of these holds
    // are dropped when drained, since their owners are no longer held.
    while (!active_.empty()) {
        const auto pointer = active_.begin()->first;
        attempt([&] { release(pointer); });
        active_.erase(pointer);
    }
    // A direct hold not delivered yet is dropped, as when its key is let go
    // (release_direct), so a modifier never taps alone ahead of its chord.
    while (!direct_.empty()) {
        attempt([&] { release_direct(direct_.begin()); });
    }
    if (error) {
        std::rethrow_exception(error);
    }
}
// A run of output is for the window focused when it began (0: none named).
// Unknown since then counts as moved, so nothing goes out unchecked.
bool OutputController::window_moved(OutputFocus current) {
    if (queue_.empty()) {
        window_ = 0;
        return false;
    }
    if (!window_) {
        window_ = current.window;
        focus_ = current.serial;
        return false;
    }
    // Inside SteamOS's Desktop, one Gamescope window, another window shows
    // only as an activation (R450).
    return current != OutputFocus{window_, focus_};
}
void OutputController::keep_direct_keys() {
    end_swipe_holds();
    std::erase_if(queue_, [this](const auto& entry) {
        if (entry->origin == Origin::DirectKey) {
            return false;
        }
        if (entry->submitted || entry->waiting) {
            if (entry->receipt) {
                entry->receipt->invalid = true;
            }
            entry->finish_only = true;
            target_.finish_delivery();
            return false;
        }
        retire_receipt(*entry);
        return true;
    });
    if (!retry_.empty() && retry_.front()->origin != Origin::DirectKey) {
        retry_uncertain_ = false; // A surviving later entry was never submitted.
    }
    std::erase_if(retry_, [](const auto& entry) {
        if (entry->origin != Origin::DirectKey) {
            retire_receipt(*entry);
            return true;
        }
        return false;
    });
    if (failed_ && retry_.empty()) {
        failed_ = false;
    }
    if (queue_.empty()) {
        window_ = 0;
    }
}
void OutputController::mark_caret_edit(Entry& entry) {
    if (!caret_dependent_ && entry.origin != Origin::Completion && !entry.automatic_space) {
        return;
    }
    entry.caret_edit = caret_edits_.lock();
    if (!entry.caret_edit) {
        entry.caret_edit = std::make_shared<char>();
        caret_edits_ = entry.caret_edit;
    }
}
void OutputController::cancel_caret_edits() {
    end_swipe_holds();
    if (!caret_edits_pending()) {
        return;
    }
    std::erase_if(queue_, [this](const auto& entry) {
        if (!entry->caret_edit) {
            return false;
        }
        if (entry->submitted || entry->waiting) {
            if (entry->receipt) {
                entry->receipt->invalid = true;
            }
            entry->finish_only = true;
            entry->caret_cancelled = true;
            target_.finish_delivery();
            return false;
        }
        retire_receipt(*entry);
        return true;
    });
    const auto first_retry = retry_.empty() ? nullptr : retry_.front().get();
    std::erase_if(retry_, [this, first_retry](const auto& entry) {
        if (!entry->caret_edit) {
            return false;
        }
        if ((entry->origin == Origin::Generated || entry->origin == Origin::Dictation) &&
            !entry->text.empty()) {
            // Enter explicitly chooses a fresh destination for standalone
            // text already offered for retry. Its generated space is no
            // longer appropriate at the new caret.
            if (entry->automatic_space && entry->text.starts_with(' ')) {
                entry->text.erase(0, 1);
                entry->automatic_space = false;
                if (entry.get() == first_retry) {
                    retry_uncertain_ = false;
                }
            }
            entry->caret_edit.reset();
            if (entry->receipt) {
                entry->receipt->invalid = true; // Its old caret no longer owns a learning prefix.
            }
            return entry->text.empty();
        }
        if (entry.get() == first_retry) {
            retry_uncertain_ = false;
        }
        retire_receipt(*entry);
        return true;
    });
    if (failed_ && retry_.empty()) {
        failed_ = false;
        status({});
    }
    if (queue_.empty()) {
        window_ = 0;
    }
}
void OutputController::drop_automatic_spaces() {
    if (!queue_.empty() && queue_.front()->automatic_space && queue_.front()->submitted) {
        if (queue_.front()->receipt && queue_.front()->origin != Origin::Completion) {
            queue_.front()->receipt->invalid = true;
        }
        target_.omit_automatic_space();
    }
    const bool first_retry_space =
        !retry_.empty() && retry_.front()->automatic_space && retry_.front()->text == " ";
    const auto strip = [](auto& entries) {
        std::erase_if(entries, [](const auto& entry) {
            if (!entry->automatic_space || entry->started || entry->submitted || entry->waiting) {
                return false;
            }
            entry->automatic_space = false;
            if (entry->receipt && entry->origin != Origin::Completion) {
                entry->receipt->invalid = true;
            }
            entry->text.erase(0, 1);
            if (entry->text.empty()) {
                retire_receipt(*entry, false); // Optional spacing never certifies a word by itself.
                return true;
            }
            return false;
        });
    };
    strip(queue_);
    strip(retry_);
    if (first_retry_space) {
        retry_uncertain_ = false; // Only the space could have gone out; the later key was unsent.
    }
    if (failed_ && retry_.empty()) {
        failed_ = false;
        status({});
    }
    if (queue_.empty()) {
        window_ = 0;
    }
}
void OutputController::InterruptedDictation::collect() {
    if (ack && *ack) {
        text.erase(0, awaiting_bytes);
        ack.reset();
    }
}
OutputController::InterruptedDictation OutputController::interrupt_dictation() {
    InterruptedDictation rest;
    for (const auto& entry : queue_) {
        if (entry->origin != Origin::Dictation || entry->private_text || entry->finish_only) {
            continue;
        }
        std::size_t delivered = entry->done_characters;
        if (entry == queue_.front() && entry->submitted) {
            delivered += target_.delivered_characters();
            rest.ack = target_.pending_text_ack();
        }
        const auto* start = entry->text.c_str();
        const auto length = static_cast<std::size_t>(g_utf8_strlen(start, -1));
        const auto* tail =
            g_utf8_offset_to_pointer(start, static_cast<glong>(std::min(delivered, length)));
        if (entry == queue_.front() && rest.ack && *tail) {
            const auto* end = entry->per_character ? g_utf8_next_char(tail) : start + entry->text.size();
            rest.awaiting_bytes = static_cast<std::size_t>(end - tail);
        }
        rest.text += tail;
    }
    // A previous failure already trimmed its acknowledged prefix.
    for (const auto& entry : retry_) {
        if (entry->origin == Origin::Dictation && !entry->private_text) {
            rest.text += entry->text;
        }
    }
    cancel();
    return rest;
}

void OutputController::cancel() {
    ++cancels_;
    window_ = 0;
    for (auto& entry : queue_) {
        retire_receipt(*entry);
    }
    for (auto& entry : retry_) {
        retire_receipt(*entry);
    }
    queue_.clear();
    retry_.clear();
    failed_ = false;
    target_.cancel_delivery();
    drop_holds();
    status({});
}
void OutputController::fail(std::size_t delivered, bool uncertain) {
    ++failures_;
    for (auto& entry : retry_) {
        retire_receipt(*entry);
    }
    retry_.clear();
    retry_uncertain_ = uncertain;
    retry_per_character_ = !queue_.empty() && queue_.front()->per_character;
    bool boundary = false, discarded = false;
    for (auto& entry : queue_) {
        if (entry->origin == Origin::Completion && entry->swipe_target != focus()) {
            retire_receipt(*entry);
            discarded = true; // No prefix in this window authorizes retrying the suffix here.
            continue;
        }
        if (entry->private_text) {
            retire_receipt(*entry);
            if (entry == queue_.front()) {
                retry_uncertain_ = false; // Only a later, unsubmitted entry can survive this one.
            }
            continue; // A failed private key is retyped deliberately, never replayed later.
        }
        if (entry->finish_only) {
            retire_receipt(*entry);
            // The field turned private after submission. Even a failed
            // acknowledgment must not put the swipe back into the retry.
            if (entry == queue_.front()) {
                retry_uncertain_ = false;
            }
            continue;
        }
        // A replacement deletes before it inserts, which is not safe to repeat:
        // a timeout leaves its delivery unknown, and if it was applied a retry
        // would delete text before the word. Like native actions, it ends the
        // retained prefix; the word can be chosen or typed again.
        if (entry->text.empty() || entry->origin == Origin::Replacement) {
            boundary = true;
        }
        if (!boundary && (!entry->repeat || entry == queue_.front())) {
            auto saved = std::make_shared<Entry>();
            saved->text = entry->text;
            saved->paced = entry->paced;
            saved->origin = entry->origin;
            saved->automatic_space = entry->automatic_space;
            saved->swipe_target = entry->swipe_target;
            saved->caret_edit = entry->caret_edit;
            saved->receipt = std::exchange(entry->receipt, {});
            if (saved->receipt && entry == queue_.front() && uncertain) {
                saved->receipt->invalid = true;
            }
            if (entry == queue_.front() && delivered) {
                // Retyping the acknowledged characters would duplicate them. A
                // count beyond the text must not walk past its end.
                const auto length = static_cast<std::size_t>(g_utf8_strlen(entry->text.c_str(), -1));
                const char* rest = g_utf8_offset_to_pointer(
                    entry->text.c_str(), static_cast<glong>(std::min(delivered, length)));
                saved->text.erase(0, static_cast<std::size_t>(rest - entry->text.c_str()));
                saved->automatic_space = false; // The leading space is among the acknowledged text.
            }
            if (!saved->text.empty()) {
                retry_.push_back(saved);
            } else {
                retire_receipt(*saved, false);
            }
        } else {
            retire_receipt(*entry);
            discarded = true;
        }
    }
    if (!automatic_spaces_allowed_) {
        drop_automatic_spaces(); // The purpose can have changed before this result arrived.
    }
    queue_.clear();
    window_ = 0; // A retry is for the window focused then.
    failed_ = true;
    discarded_ = discarded;
    drop_holds();
    status(ui(retry_.empty() ? "output.input-not-sent"
              : discarded    ? "output.not-sent-actions-discarded"
                             : "output.not-sent"));
}
bool OutputController::repeat_precedes_edit(std::uint64_t order) const {
    if (last_repeat_sent_ > order) {
        return true;
    }
    // The scheduler queues a repeat only when the queue is empty.
    if (queue_.empty() || queue_.front()->repeat_order <= order) {
        return false;
    }
    const auto held = queue_.front()->owner.lock();
    return held && held->held;
}
bool OutputController::settling() const {
    if (queue_.empty() || queue_.front()->started) {
        return false;
    }
    // A live Ctrl+V can finish before the field requests its text. A later
    // Unicode key must not replace that offer. Direct keys and private
    // typing never need the clipboard and keep their usual timing.
    const auto& entry = *queue_.front();
    if (!desktop_paste_.expired() && !entry.text.empty() && !entry.private_text && !private_text_ &&
        target_.uses_desktop_paste(entry.text)) {
        return true;
    }
    return paced_time_pending_ || now_ < text_ready_at_ ||
           (queue_.front()->paced &&
            (text_time_pending_ || (last_text_at_ >= 0 && now_ < last_text_at_ + composition_gap)));
}
void OutputController::note_text_time(bool paced, bool fresh_tick) {
    if (fresh_tick) {
        last_text_at_ = now_;
        if (paced) {
            text_ready_at_ = now_ + composition_gap;
        }
    } else {
        // Toolbar commits and synchronous results can happen long after the
        // last tick. A cached clock must not backdate their settling period.
        text_time_pending_ = true;
        paced_time_pending_ |= paced;
    }
}
void OutputController::drain(bool fresh_tick) {
    retire_moved_holds();
    if (!enabled_ || failed_) {
        return;
    }
    // Another window took focus while this run went out, so the rest would
    // reach it. Text the target finished before then arrived in the window
    // before: the loop still collects its result, and stops what follows.
    while (!queue_.empty()) {
        retire_moved_holds();
        auto entry = queue_.front();
        if (entry->repeat) {
            const auto owner = entry->owner.lock();
            if ((!owner || !owner->held) &&
                (!entry->started || (entry->swipe_target && *entry->swipe_target != focus()))) {
                if (entry->submitted || entry->waiting) {
                    target_.cancel_delivery();
                }
                queue_.pop_front(); // A retired repeat is never retained for Enter's retry.
                retire_receipt(*entry);
                continue;
            }
        }
        // Checked before each entry: one acknowledged in this loop can be
        // the moment focus moved (R450). Inside SteamOS's Desktop another
        // window shows only as an activation.
        const auto current = focus();
        const bool moved =
            window_moved(current) || (entry->swipe_target && *entry->swipe_target != current);
        if (!entry->submitted && moved) {
            target_.cancel_delivery(); // ends a native key waiting for its result
            // Nothing of it went out, beyond the characters of one going
            // a character at a time that are already in.
            fail(entry->done_characters, false);
            return;
        }
        if (settling()) {
            return;
        }
        if (!entry->started && target_.output_blocked()) {
            return;
        }
        if (!entry->text.empty()) {
            // Queued keys and held repeats stay private after a public hint.
            // A private destination also upgrades older keys before dispatch.
            entry->private_text |= private_text_;
            target_.set_private_text(entry->private_text);
            // Never attempt a Unicode commit while a physical chord is held.
            // A modifier a lock keeps down (KeyboardState::hold_down) would
            // hold the text back until unlock: it comes up for the text, and
            // the next key that uses it presses it again (holds()). A key a
            // hand holds still makes the text wait.
            if (!delivered_.empty()) {
                lift_modifier_holds();
                if (!delivered_.empty()) {
                    return;
                }
                continue; // Recheck focus after the release reached the target.
            }
            if (!entry->started) {
                note_text_time(entry->paced, fresh_tick);
                entry->started = true;
                // A streaming client's computer types pasted text itself, and
                // a Linux one loses characters of a longer paste: mixed text
                // goes a character at a time, ASCII as keys and the rest as
                // one-character pastes (docs/streamed-games.md).
                entry->one_by_one = !entry->delete_before && target_.stream_focused() &&
                                    g_utf8_strlen(entry->text.c_str(), -1) > 1 &&
                                    std::any_of(entry->text.begin(), entry->text.end(), [](char c) {
                                        return static_cast<unsigned char>(c) > 0x7e;
                                    });
            }
            const auto piece =
                entry->one_by_one
                    ? entry->text.substr(entry->done_bytes,
                                         static_cast<std::size_t>(
                                             g_utf8_next_char(entry->text.c_str() + entry->done_bytes) -
                                             (entry->text.c_str() + entry->done_bytes)))
                    : entry->text;
            const bool in_flight = target_.character_in_flight();
            // Polling the commit consumes the transport's failure evidence.
            const bool unsent = entry->submitted && target_.text_failed_unsent();
            const bool accepted =
                entry->delete_before ? target_.replace_text(entry->delete_before, entry->text)
                : entry->origin == Origin::Dictation ? target_.commit_dictation_text(piece)
                                                     : target_.commit_text(piece);
            const bool pending = !accepted && target_.text_pending();
            if (entry->repeat && (accepted || pending)) {
                last_repeat_sent_ = entry->repeat_order;
            }
            if (!accepted) {
                if (pending) {
                    // Save the unit before cancellation can retire the sink's request.
                    entry->per_character = entry->one_by_one || target_.per_character_delivery();
                    if (moved) {
                        // Still going out: its acknowledged characters arrived,
                        // and one in flight may have; between characters, none
                        // is. Read both before the cancel ends the commit.
                        const auto delivered = entry->done_characters + target_.delivered_characters();
                        const bool uncertain = target_.character_in_flight();
                        target_.cancel_delivery();
                        fail(delivered, uncertain);
                        return;
                    }
                    entry->submitted = true;
                    return;
                }
                note_text_time(entry->paced, fresh_tick);
                if (entry->caret_cancelled) {
                    // The obsolete edit's final acknowledgment is collected,
                    // including failure. It must not take later deliberate
                    // input into its failure/retry run.
                    ++failures_;
                } else {
                    if (entry->private_text) {
                        // Some routes can only paste Unicode. Refuse this key
                        // without keeping it for Enter or blocking later keys.
                        entry->held = false;
                        if (const auto owner = entry->owner.lock()) {
                            owner->held = false;
                        }
                        queue_.pop_front();
                        retire_receipt(*entry);
                        if (queue_.empty()) {
                            window_ = 0;
                        }
                        ++failures_;
                        discarded_ = true;
                        status(ui("output.input-not-sent"));
                        return;
                    }
                    // A refusal before submission sent nothing; the target may
                    // still report the count of an earlier, finished commit.
                    fail(entry->done_characters +
                             (entry->submitted ? target_.delivered_characters() : 0),
                         entry->submitted && !unsent && (!moved || in_flight));
                    return;
                }
            }
            note_text_time(entry->paced, fresh_tick);
            if (entry->one_by_one && !entry->finish_only) {
                entry->done_bytes += piece.size();
                ++entry->done_characters;
                entry->submitted = false;
                if (entry->done_bytes < entry->text.size()) {
                    continue; // The next character, as the target allows.
                }
            }
        } else if (entry->origin == Origin::CompanionShortcut) {
            // A macro must observe rejection before its next step, even if
            // its normal inter-key delay has already elapsed. The host owns
            // both edges of this tap, independently of physical key holds.
            if (current != entry->hold_target) {
                target_.cancel_delivery();
                fail();
                return;
            }
            entry->started = true;
            const auto result = target_.deliver_shortcut(entry->codes, entry->companion_layout);
            entry->waiting = result == Delivery::Waiting;
            if (entry->waiting) {
                return;
            }
            if (result == Delivery::Failure) {
                ++failures_;
                retire_receipt(*entry);
                queue_.pop_front();
                status(ui("output.input-not-sent"));
                return;
            }
        } else {
            // A streaming client reads a key pressed again at once as its
            // repeat, and drops it: its taps go a little apart.
            if (!entry->started && !entry->repeat && last_key_at_ >= 0 &&
                now_ - last_key_at_ < stream_key_gap && target_.stream_focused()) {
                return;
            }
            while (entry->next < entry->codes.size()) {
                const int code = entry->codes[entry->next];
                if (!entry->waiting) {
                    // A synchronous modifier acknowledgement can change focus.
                    // Release acquired codes through fail(), but never start the
                    // next down of this chord in the new destination.
                    const auto destination = focus();
                    if (window_moved(destination) ||
                        (entry->companion_layout &&
                         entry->companion_layout != target_.key_layout(entry->codes.back())) ||
                        (entry->still_valid &&
                         !entry->still_valid(entry->next + 1 == entry->codes.size())) ||
                        (entry->swipe_target && *entry->swipe_target != destination)) {
                        target_.cancel_delivery();
                        fail(0, false);
                        return;
                    }
                    entry->started = true;
                    entry->acquired.push_back(code);
                    if (delivered_[code]++ != 0) {
                        ++entry->next;
                        continue;
                    }
                }
                if (entry->receipt && entry->next + 1 == entry->codes.size()) {
                    entry->receipt->native_triggered = true;
                }
                const auto result =
                    target_.deliver_key(code, entry->repeat && !entry->repeat_as_taps ? 2 : 1);
                if (entry->repeat && entry->repeat_as_taps && result != Delivery::Failure) {
                    last_repeat_sent_ = entry->repeat_order;
                }
                if (result == Delivery::Waiting) {
                    entry->waiting = true;
                    return;
                }
                entry->waiting = false;
                if (result == Delivery::Failure) {
                    if (entry->caret_cancelled) {
                        ++failures_;
                        break; // Release only its acquired codes, then keep deliberate input.
                    }
                    fail();
                    return;
                }
                ++entry->next;
                if (entry->finish_only) {
                    break; // Release the acknowledged key without starting the rest of the chord.
                }
            }
        }
        queue_.pop_front();
        retire_receipt(*entry, entry->finish_only || entry->private_text);
        ++completed_;
        if (entry->text.empty()) {
            last_key_at_ = now_;
        }
        if (entry->held) {
            entry->repeat_at = now_ + entry->first_repeat;
            if (entry->repeat_as_taps) {
                release_codes(*entry);
            }
            for (int code : entry->released_modifiers) {
                release_codes(*entry, code);
            }
        } else {
            release_codes(*entry);
        }
        if (auto owner = entry->owner.lock()) {
            owner->repeat_at = now_ + repeat_gap(*owner);
        }
    }
    window_ = 0; // The run is out; the next one belongs to the window then.
    if (status_.key != waiting_status || !target_.output_blocked()) {
        status({});
    }
}
bool OutputController::tick(double now) {
    now_ = now;
    // Anchor out-of-tick submissions/results to an observed frame, including
    // after cancel: only timestamps survive, never old text or target state.
    if (std::exchange(text_time_pending_, false)) {
        last_text_at_ = now;
    }
    if (std::exchange(paced_time_pending_, false)) {
        text_ready_at_ = now + composition_gap;
    }
    const auto completed = completed_;
    drain(true);
    retire_moved_holds();
    if (queue_.empty() && !failed_ && enabled_) {
        if (status_.key == waiting_status && !target_.output_blocked()) {
            status({});
        }
        std::set<int> repeated;
        for (const auto& [pointer, held] : active_) {
            (void)pointer;
            if (!held->started || !held->held || now < held->repeat_at ||
                (held->text.empty() && !held->repeat_code)) {
                continue;
            }
            if (held->text.empty() && !repeated.insert(held->repeat_code).second) {
                continue;
            }
            auto entry = std::make_shared<Entry>();
            entry->text = held->text;
            entry->private_text = held->private_text;
            entry->swipe_target = held->hold_target;
            entry->repeat = true;
            entry->origin = Origin::DirectKey;
            entry->repeat_order = ++repeats_queued_;
            entry->owner = held;
            if (held->repeat_as_taps) {
                entry->repeat_as_taps = true;
                entry->codes = {held->repeat_code};
                queue_.push_back(entry);
                note_queued(*entry);
            } else if (entry->text.empty()) {
                // Repeat borrows the original hold, so it never owns another up.
                const auto result = target_.deliver_key(held->repeat_code, 2);
                if (result == Delivery::Failure) {
                    fail();
                    break;
                }
                last_repeat_sent_ = entry->repeat_order;
                if (result == Delivery::Waiting) {
                    entry->codes = {held->repeat_code};
                    entry->started = entry->waiting = true;
                    queue_.push_back(entry);
                    note_queued(*entry);
                }
            } else {
                queue_.push_back(entry);
                note_queued(*entry);
            }
            held->repeat_at = now + repeat_gap(*held);
            if (!queue_.empty()) {
                drain(true);
                break;
            }
        }
    }
    // Waiting for a chunk's settling deadline does not change anything the UI
    // can draw. Keep normal pending-delivery behavior and report real progress.
    return status_changed_ || (!queue_.empty() && (!settling() || completed_ != completed));
}
} // namespace framekeyboard
