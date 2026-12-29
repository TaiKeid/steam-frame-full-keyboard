#include "framekeyboard/ei_input.hpp"
#include "framekeyboard/local_socket.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <glib.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <unistd.h>

namespace framekeyboard {
fs::path gamescope_text_socket(const fs::path& input_socket, const fs::path& explicit_text) {
    if (!explicit_text.empty()) {
        return explicit_text;
    }
    const auto name = input_socket.filename().string();
    constexpr std::string_view prefix = "gamescope-", suffix = "-ei";
    if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) ||
        !name.ends_with(suffix)) {
        return {};
    }
    const auto number = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (number.empty() || number.find_first_not_of("0123456789") != std::string::npos) {
        return {};
    }
    // Relative names resolve under XDG_RUNTIME_DIR in both libei and Wayland.
    return input_socket.parent_path() / name.substr(0, name.size() - suffix.size());
}
EiSink::EiSink(const fs::path& socket, const fs::path& text_socket, GamescopeText::Clock clock)
    : socket_(socket), text_socket_(gamescope_text_socket(socket, text_socket)),
      clock_(clock ? std::move(clock) : GamescopeText::Clock([] {
          return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
              .count();
      })) {
    try {
        if (!connect()) {
            throw std::runtime_error("Cannot connect to compositor keyboard socket: " + socket.string());
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!pump() && !disconnected_ && std::chrono::steady_clock::now() < deadline) {
            pollfd fd{ei_get_fd(context_), POLLIN, 0};
            poll(&fd, 1, 50);
        }
        if (!resumed_) {
            throw std::runtime_error("Compositor did not provide an active keyboard");
        }
    } catch (...) {
        if (keyboard_) {
            keyboard_ = ei_device_unref(keyboard_);
        }
        if (context_) {
            context_ = ei_unref(context_);
        }
        throw;
    }
}
bool EiSink::connect() {
    if (keyboard_) {
        keyboard_ = ei_device_unref(keyboard_);
    }
    if (context_) {
        context_ = ei_unref(context_);
    }
    keymap_.reset();
    num_lock_.reset();
    group_ = sequence_ = 0;
    held_.clear();
    resumed_ = false;
    disconnected_ = true;
    context_ = ei_new_sender(nullptr);
    if (!context_) {
        return false;
    }
    ei_configure_name(context_, "Full Keyboard");
    const int fd = connect_local_socket(socket_);
    if (fd < 0) {
        return false;
    }
    // libei owns fd, including on setup failure. No handshake wait here;
    // subsequent frames dispatch it, with a bounded negotiation deadline.
    if (ei_setup_backend_fd(context_, fd) != 0) {
        return false;
    }
    disconnected_ = false;
    connect_deadline_ = clock_() + 3;
    return true;
}
void EiSink::connection_lost() {
    input_reset_ |= resumed_ || keyboard_;
    disconnected_ = true;
    resumed_ = false;
    held_.clear();
    num_lock_.reset();
    keymap_.reset();
    disconnect_text();
    text_retry_at_ = 0;
    text_retry_delay_ = 1;
    retry_at_ = clock_() + retry_delay_;
    retry_delay_ = std::min(30.0, retry_delay_ * 2);
}
void EiSink::disconnect_text() {
    // The owner collects its interrupted commit after pump() reports loss.
    // Keep the last acknowledgement even if it arrived in this very pump.
    if (text_) {
        disconnected_acknowledged_ = text_->pending() ? text_->acknowledged() : 0;
        disconnected_in_flight_ = text_->pending() && text_->in_flight();
        text_.reset();
    }
}
void EiSink::service_text() {
    if (text_socket_.empty() || disconnected_ || !resumed_) {
        return; // Never let Wayland fall back to an unrelated default display.
    }
    if (text_ && text_->ready()) {
        text_retry_delay_ = 1;
    }
    if (text_ && text_->failed()) {
        disconnect_text();
        text_retry_at_ = clock_() + text_retry_delay_;
        text_retry_delay_ = std::min(30.0, text_retry_delay_ * 2);
    }
    if (!text_ && clock_() >= text_retry_at_) {
        try {
            text_ = std::make_unique<GamescopeText>(text_socket_.string(), clock_);
            text_->set_character_gap(character_gap_);
            text_->set_continuation_guard([this] { return text_continuation_allowed(); });
        } catch (const std::exception&) {
            text_retry_at_ = clock_() + text_retry_delay_;
            text_retry_delay_ = std::min(30.0, text_retry_delay_ * 2);
        }
    }
}
bool EiSink::text_continuation_allowed() const {
    return text_focus_ == std::pair{focused_window(), focus_serial()} && (!text_guard_ || text_guard_());
}
void EiSink::set_character_gap(double seconds) {
    character_gap_ = seconds;
    if (text_) {
        text_->set_character_gap(seconds);
    }
}
void EiSink::set_private_text(bool value) {
    private_text_ = value;
    if (value && entry_ && entry_->write) {
        entry_->no_fallback = true;
    }
    if (value && entry_ && entry_->write && entering() && entry_->next < entry_->keys.size()) {
        // Its public clipboard write already happened, but no further paste
        // chord may enter a now-private field. Keep the original result owned
        // until its caller polls it; never replace a half-issued chord.
        entry_->uncertain = character_in_flight();
        release_entry_keys();
        if (entry_->next >= entry_->paste_trigger) {
            // The paste key already went down. Releases finish the chord;
            // retain its receipt barrier before any following direct input.
            entry_->next = entry_->keys.size();
        } else {
            entry_->failed = true;
            entry_delivered_ = entered(*entry_);
        }
    }
}
bool EiSink::text_available() {
    service_text();
    return !disconnected_ && resumed_ && text_ && text_->ready();
}
bool EiSink::commit(const std::string& text, bool dictation) {
    follow_focus(); // Decided by the window that has the keys now.
    if (entry_ && entry_->unread && !entry_->stopped && entry_->text == text && !entry_->deletions) {
        if (entry_->no_fallback || private_text_) {
            entry_->unread = false;
            entry_->failed = true;
            return enter(text, 0,
                         dictation); // Collect the original refusal without a new Gamescope request.
        }
        // No one read the paste, as Moonlight's own windows don't: they take
        // Gamescope's typing, and nothing of the paste arrived. Until
        // Gamescope takes the commit, the paste's count of none stands.
        const auto source_focus = entry_->focus;
        entry_.reset();
        entry_delivered_ = 0;
        text_focus_ = source_focus;
        if (!pump() || input_reset_ || !held_.empty() || !text_available() ||
            !text_continuation_allowed()) {
            return false;
        }
        const bool ok = text_->commit(text, 0, on_keymap(text));
        if (ok || text_->pending()) {
            last_entry_ = false;
        }
        return ok;
    }
    if (entry_ || needs_entry(text)) {
        return enter(text, 0, dictation);
    }
    last_entry_ = false;
    if (!text_ || !text_->pending()) {
        text_focus_ = {focused_window(), focus_serial()};
    }
    return pump() && !input_reset_ && held_.empty() && text_available() &&
           text_->commit(text, 0, on_keymap(text));
}
bool EiSink::replace_text(std::size_t delete_before, const std::string& text) {
    follow_focus();
    // A streaming client never sees Gamescope's deletions (replaces_text),
    // and a whole word pasted at once loses characters on a Linux computer:
    // refused, the replacement fails, and App's next one goes as Backspace
    // taps. A Gamescope commit already out still reports its result here.
    if (stream_now_ && delete_before > 0 && !entry_ && !(text_ && text_->pending())) {
        return false;
    }
    if (entry_ || needs_entry(text)) {
        return enter(text, delete_before);
    }
    last_entry_ = false;
    if (!text_ || !text_->pending()) {
        text_focus_ = {focused_window(), focus_serial()};
    }
    return pump() && !input_reset_ && held_.empty() && text_available() &&
           text_->commit(text, delete_before, on_keymap(text));
}
std::size_t EiSink::delivered_characters() const {
    // A completed entry still owns its result until the queue collects it.
    if (last_entry_ && entry_) {
        return entered(*entry_);
    }
    return last_entry_ ? entry_delivered_ : text_ ? text_->acknowledged() : disconnected_acknowledged_;
}
bool EiSink::per_character_delivery() const {
    // A desktop entry without a clipboard write sends one Unicode value at a time.
    return entry_ ? !entry_->write : text_ && text_->per_character_delivery();
}
// An entry's character is in flight from its first key to its last, whose
// press already types it; a paste may come any time after Ctrl+V. A
// finished entry, or one between characters, has none.
bool EiSink::character_in_flight() const {
    if (!entry_) {
        return text_ ? text_->in_flight() : disconnected_in_flight_;
    }
    if (entry_->failed) {
        return entry_->uncertain;
    }
    if (!entering()) {
        return false;
    }
    const auto& entry = *entry_;
    if (entry.write) {
        return entry.next >= entry.paste_trigger;
    }
    // The deletions' taps come before the first character.
    return entry.next > 2 * entry.deletions &&
           std::find(entry.character_ends.begin(), entry.character_ends.end(), entry.next) ==
               entry.character_ends.end();
}
// Whole characters count as delivered.
std::size_t EiSink::entered(const Entry& entry) {
    if (entry.write) {
        // Pressing V alone confirms nothing. A settled paste covers the
        // entire text, including a final piece shorter than the chunk limit.
        return entry.taken ? static_cast<std::size_t>(g_utf8_strlen(entry.text.c_str(), -1)) : 0;
    }
    return static_cast<std::size_t>(std::count_if(entry.character_ends.begin(),
                                                  entry.character_ends.end(),
                                                  [&](auto end) { return end <= entry.next; }));
}
void EiSink::cancel_text() {
    disconnected_acknowledged_ = 0;
    disconnected_in_flight_ = false;
    if (text_) {
        text_->cancel();
    }
    if (entry_) {
        // Hiding or a target change: nothing more goes out, and what the
        // entry holds is released now. A half-entered code may stay as IBus
        // preedit; cleaning it up with more keys could reach another target.
        release_entry_keys();
        entry_.reset();
    }
}
void EiSink::finish_delivery() {
    if (text_) {
        text_->finish();
    }
    if (entry_) {
        // Preserve the request identity and delivered count until its owner
        // polls it, without completing Unicode preedit through extra keys.
        entry_delivered_ = entered(*entry_);
        release_entry_keys();
        entry_->stopped = true;
    }
}
// Releases the keys an entry holds, the key before its modifiers. Native
// downs wait while an entry runs, so every held key is the entry's.
void EiSink::release_entry_keys() {
    if (disconnected_ || !resumed_ || !keyboard_ || held_.empty()) {
        held_.clear(); // EIS released them with the device
        return;
    }
    std::vector<int> codes(held_.begin(), held_.end());
    std::stable_partition(codes.begin(), codes.end(), [](int code) { return !is_modifier(code); });
    for (const int code : codes) {
        ei_device_keyboard_key(keyboard_, static_cast<std::uint32_t>(code), false);
    }
    ei_device_frame(keyboard_, ei_now(context_));
    ei_dispatch(context_);
    held_.clear();
}
// The nested desktop reads Gamescope's keys with its own keymap, so text
// beyond printable ASCII cannot go through Gamescope's temporary keymap there.
bool EiSink::desktop_target() {
    if (desktop_focused_) {
        return desktop_focused_();
    }
    const auto* focus = desktop_focus();
    return focus && focus->focused();
}
void EiSink::follow_focus() {
    const bool streaming = stream_now_;
    desktop_now_ = desktop_target();
    stream_now_ = !desktop_now_ && stream_target();
    if (stream_now_ && !streaming) {
        // Readers are judged anew for each streaming focus, so a misjudged
        // one doesn't last.
        stream_readers_.clear();
        stream_takers_.clear();
    }
}
bool EiSink::stream_target() {
    if (stream_focused_) {
        return stream_focused_();
    }
    const auto* focus = desktop_focus();
    return focus && focus->streaming();
}
DesktopFocus* EiSink::desktop_focus() const {
    if (text_socket_.empty()) {
        return nullptr;
    }
    if (!desktop_) {
        // Gamescope publishes its focus on its first X display, where Steam runs.
        const char* display = std::getenv("DISPLAY");
        // The input's watcher alone follows the Desktop's apps, for the keys.
        desktop_ = std::make_unique<DesktopFocus>(display && *display ? display : ":0", true);
    }
    return desktop_.get();
}
EditKeys EiSink::edit_keys() const {
    if (edit_keys_) {
        return edit_keys_();
    }
    const auto* focus = desktop_focus();
    return focus ? focus->edit_keys() : EditKeys::Standard;
}
bool EiSink::edit_keys_known() const {
    const auto* focus = edit_keys_ ? nullptr : desktop_focus();
    return !focus || focus->edit_keys_known();
}
bool EiSink::needs_entry(const std::string& text) const {
    // A Gamescope commit already out reports its result to the same call,
    // even once the Desktop has taken focus.
    // A streaming client takes Enter and Tab as Gamescope's keys; only text
    // beyond ASCII needs its paste.
    return (desktop_now_ || stream_now_) && !(text_ && text_->pending()) &&
           std::any_of(text.begin(), text.end(), [&](char c) {
               return stream_now_ ? static_cast<unsigned char>(c) > 0x7e : c < 0x20 || c > 0x7e;
           });
}
bool EiSink::enter(const std::string& text, std::size_t deletions, bool dictation) {
    if (entry_) {
        // The first call starts entry; repeating it reports the result.
        if (entering() || text != entry_->text || deletions != entry_->deletions) {
            return false;
        }
        const bool ok = entry_->stopped || (!entry_->failed && !entry_->unread);
        entry_.reset();
        return ok;
    }
    if (!pump() || input_reset_ || !held_.empty() || (text_ && text_->busy()) || text.empty() ||
        text.find('\0') != std::string::npos ||
        !g_utf8_validate(text.c_str(), static_cast<gssize>(text.size()), nullptr) ||
        g_utf8_strlen(text.c_str(), -1) > 32 || deletions > 64) {
        return false;
    }
    // Physical keys: the desktop's own keymap reads them, so they must be
    // where U, the hex digits and Space are on US-like layouts.
    static constexpr int digits[]{KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7,
                                  KEY_8, KEY_9, KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F};
    Entry entry;
    entry.focus = {focused_window(), focus_serial()};
    entry.text = text;
    entry.private_text = private_text_;
    entry.deletions = deletions;
    const auto tap = [&](int code) {
        entry.keys.emplace_back(code, 1);
        entry.keys.emplace_back(code, 0);
    };
    for (std::size_t i = 0; i < deletions; ++i) {
        tap(KEY_BACKSPACE);
    }
    entry.stream = stream_now_;
    auto* const clipboard = entry_clipboard(entry);
    if (entry.stream && !clipboard) {
        return false; // A streaming client takes no Unicode entry.
    }
    if (clipboard) {
        // Gamescope can't show the Desktop's own focus, so only a shell's
        // terminal hint changes the chord there. Moonlight types the text
        // it finds on the clipboard at Ctrl+Alt+Shift+V. Physical V, as for U
        // above.
        const auto paste =
            entry.stream ? EditChord{{KEY_LEFTCTRL, KEY_LEFTALT, KEY_LEFTSHIFT}, XKB_KEY_v, "KeyV"}
                         : edit_chord(EditAction::Paste, combine_edit_keys(edit_keys(), terminal_hint_));
        if (!paste.sends()) {
            return false; // Nothing written: the clipboard keeps what it held.
        }
        // The text may arrive any time after the paste keys, so none counts as delivered.
        entry.write = entry.stream ? clipboard->write_gamescope(text)
                                   : clipboard->write_for_desktop(text, desktop_compositor());
        if (entry.stream) {
            entry.served = clipboard->served(); // Baseline for the streaming client's reader history.
        } else if (dictation) {
            // Only dictated chunks need the quiet interval. Do not add it to
            // every key, IME choice or emoji delivered through Desktop Paste.
            entry.dictation_paste.emplace();
        }
        entry.paste_at = entry.keys.size();
        for (const int modifier : paste.modifiers) {
            entry.keys.emplace_back(modifier, 1);
        }
        entry.paste_trigger = entry.keys.size() + 1;
        tap(key_code(paste.key));
        for (auto modifier = paste.modifiers.rbegin(); modifier != paste.modifiers.rend(); ++modifier) {
            entry.keys.emplace_back(*modifier, 0);
        }
    }
    for (const char* p = clipboard ? "" : text.c_str(); *p; p = g_utf8_next_char(p)) {
        const auto character = g_utf8_get_char(p);
        if (character == ' ') {
            tap(KEY_SPACE);
        } else if (character == '\n') {
            tap(KEY_ENTER);
        } else {
            entry.keys.insert(entry.keys.end(), {{KEY_LEFTCTRL, 1}, {KEY_LEFTSHIFT, 1}});
            tap(KEY_U);
            entry.keys.insert(entry.keys.end(), {{KEY_LEFTSHIFT, 0}, {KEY_LEFTCTRL, 0}});
            char hex[16];
            std::snprintf(hex, sizeof hex, "%x", character);
            for (const char* h = hex; *h; ++h) {
                tap(digits[*h <= '9' ? *h - '0' : *h - 'a' + 10]);
            }
            tap(KEY_SPACE); // ends the entry and commits the character
        }
        entry.character_ends.push_back(entry.keys.size());
    }
    entry.next_at = clock_();
    last_entry_ = true;
    entry_delivered_ = 0;
    entry_ = std::move(entry);
    advance_entry();
    return false;
}
// A streaming client's paste is done once the client has read it and its
// reads have stopped for stream_settle. Moonlight reads twice, a round trip
// apart: SDL asks whether the clipboard holds text, then for the text.
// Written sooner, the next character would reach its second read, and that
// read, landing before the next shortcut, would have it taken for Gamescope.
// A reader that read before the shortcut, as Gamescope does every new
// clipboard, doesn't count, however late.
void EiSink::follow_stream_reads(Entry& entry, const Clipboard* clipboard) {
    const auto served = clipboard ? clipboard->served() : entry.served;
    if (served != entry.served) {
        entry.read = true;
        const auto readers = clipboard->readers_since(entry.served);
        entry.served = served;
        const auto client = [&](std::uint64_t reader) { return !stream_readers_.contains(reader); };
        if (!readers || std::any_of(readers->begin(), readers->end(), client)) {
            entry.read_at = clock_();
        }
        for (const auto reader : readers.value_or(std::vector<std::uint64_t>{})) {
            if (client(reader)) {
                stream_takers_.insert(reader);
            }
        }
        if (stream_takers_.size() > 64) {
            stream_takers_.clear();
        }
    }
    // Reads that never stop still end it at the paste's deadline: the client read it.
    entry.taken =
        entry.read_at && (clock_() - *entry.read_at >= stream_settle || clock_() >= entry.deadline);
}
// One key event per call, at least entry_gap apart.
void EiSink::advance_entry() {
    if (!entering()) {
        return;
    }
    auto& entry = *entry_;
    // The connection went down (EIS released our keys with it), or the
    // Desktop or the streaming client lost focus, so the rest would reach
    // another application.
    if (disconnected_ || !resumed_ || input_reset_ || !keyboard_ ||
        !(entry.stream ? stream_now_ : desktop_now_)) {
        entry.uncertain = character_in_flight();
        release_entry_keys();
        entry.failed = true;
        entry_delivered_ = entered(entry);
        return;
    }
    auto* const clipboard = entry_clipboard(entry);
    if (entry.write && entry.next == entry.keys.size()) {
        // Ctrl+V is out: done once an application asks for the text.
        if (entry.stream) {
            follow_stream_reads(entry, clipboard);
        } else {
            // Other compositors can still be serving earlier clipboard writes.
            const Clipboard::Write write{*entry.write, Clipboard::Target::Desktop};
            if (entry.dictation_paste) {
                const auto result =
                    entry.dictation_paste->check(clipboard, write, clock_(), entry.deadline);
                entry.taken = result == Clipboard::PasteResult::Complete;
                entry.failed = entry.uncertain = result == Clipboard::PasteResult::Uncertain ||
                                                 result == Clipboard::PasteResult::NotTaken;
                return;
            }
            const auto readers = clipboard ? clipboard->transfers(write) : std::nullopt;
            if (!readers || readers->failed_after(entry.served)) {
                entry.failed = entry.uncertain = true;
                return;
            }
            entry.taken = readers->completed_after(entry.served) && !readers->writing;
        }
        if (!entry.taken && clock_() >= entry.deadline) {
            // No one read it: Moonlight's own windows ignore its paste
            // shortcut, so nothing arrived and the text may still be typed
            // (commit_text). A read not credited to the client may have been
            // its own: then it failed, and may have arrived.
            entry.unread = entry.stream && !entry.read;
            entry.failed = !entry.unread;
            entry.uncertain = !entry.unread;
        }
        return;
    }
    if (clock_() < entry.next_at) {
        return;
    }
    if (entry.focus != std::pair{focused_window(), focus_serial()} || (text_guard_ && !text_guard_())) {
        entry.uncertain = character_in_flight();
        release_entry_keys();
        entry.failed = true;
        entry_delivered_ = entered(entry);
        return;
    }
    // Desktop chord keys are paced. Ownership may be revoked while Ctrl is down.
    if (entry.write && entry.next > entry.paste_at && entry.next < entry.paste_trigger &&
        (!clipboard ||
         !clipboard->desktop_result_for(*entry.write, desktop_compositor()).value_or(false))) {
        release_entry_keys();
        entry.failed = true;
        return;
    }
    if (entry.write && entry.next == entry.paste_at) {
        // Only the Desktop's own clipboard will do: owning Gamescope's X
        // displays alone, Ctrl+V would paste what the Desktop held before. A
        // streaming client reads Gamescope's.
        const auto owned = !clipboard ? std::optional<bool>(false)
                           : entry.stream
                               ? clipboard->gamescope_result(*entry.write)
                               : clipboard->desktop_result_for(*entry.write, desktop_compositor());
        if (!owned) {
            // The clipboard is still being set. An X display that accepts the
            // connection but never answers must not hold every key back.
            if (!entry.clipboard_since) {
                entry.clipboard_since = clock_();
            } else if (clock_() - *entry.clipboard_since >= paste_wait) {
                entry.failed = true; // nothing pasted, so nothing to finish
            }
            return;
        }
        if (!*owned) {
            entry.failed = true; // nothing pasted, so nothing to finish
            return;
        }
        if (entry.stream) {
            const auto served = clipboard->served();
            // Gamescope reads a new clipboard itself at once. Counted as
            // Moonlight's, it would let the next character's write overtake
            // the paste, landing it amid later keys: the shortcut waits
            // until no read has come for stream_quiet, and whoever read
            // meanwhile doesn't count after it. Reads that never stop fail
            // the paste rather than holding every key back.
            entry.owned_at = entry.owned_at.value_or(clock_());
            if (clock_() - *entry.owned_at >= paste_wait) {
                entry.failed = true; // nothing pasted, so nothing to finish
                return;
            }
            if (const auto readers = clipboard->readers_since(entry.served)) {
                for (const auto reader : *readers) {
                    if (!stream_takers_.contains(reader)) {
                        stream_readers_.insert(reader);
                    }
                }
                if (stream_readers_.size() > 64) {
                    stream_readers_.clear(); // Only Gamescope's few are kept.
                }
            }
            if (!entry.quiet_since || served != entry.served) {
                entry.quiet_since = clock_();
                entry.served = served;
                return;
            }
            if (clock_() - *entry.quiet_since < stream_quiet) {
                return;
            }
            entry.served = served;
        }
    }
    if (entry.write && !entry.stream && entry.next + 1 == entry.paste_trigger) {
        // Desktop chord keys are paced. Ignore every read already started
        // before V (or the terminal's equivalent), including one still writing.
        const auto boundary = clipboard->paste_boundary({*entry.write, Clipboard::Target::Desktop});
        if (!boundary) {
            release_entry_keys();
            entry.failed = true;
            return;
        }
        entry.served = *boundary;
        if (entry.dictation_paste) {
            entry.dictation_paste->after = *boundary;
        }
    }
    // A streaming client's paste shortcut goes out whole once the clipboard
    // holds the text: its keys all differ, so none reads as a repeat, and
    // a key a frame would make each character take tens of milliseconds.
    // Other keys, as Backspace taps, keep their gap.
    const bool burst = entry.stream && entry.write && entry.next >= entry.paste_at;
    do {
        const auto [code, value] = entry.keys[entry.next++];
        if (value) {
            held_.insert(code);
        } else {
            held_.erase(code);
        }
        ei_device_keyboard_key(keyboard_, static_cast<std::uint32_t>(code), value != 0);
        ei_device_frame(keyboard_, ei_now(context_));
    } while (burst && entry.next < entry.keys.size());
    ei_dispatch(context_);
    entry.next_at = clock_() + entry_gap;
    entry.deadline = clock_() + paste_wait;
}
// Whether Gamescope can type every character of a multi-character text on its
// ordinary keymap, so committing them one by one avoids its temporary keymap.
// Mirrors ime.cpp try_type_keysym: one key level with exactly that keysym,
// reached with at most Shift, Control and Alt. Only the current group counts,
// because Gamescope presses the key without changing the group.
bool EiSink::on_keymap(const std::string& text) const {
    if (per_character_) {
        return *per_character_;
    }
    if (g_utf8_strlen(text.c_str(), -1) < 2) {
        return false;
    }
    if (!keymap_) {
        // Gamescope's libei device sends no keymap. Its ordinary keymap is the
        // layout Steam pushes (US by default), where printable ASCII needs no
        // AltGr; other text keeps the single temporary-keymap commit.
        return std::all_of(text.begin(), text.end(), [](char c) { return c >= 0x20 && c <= 0x7e; });
    }
    auto* map = keymap_.get();
    xkb_mod_mask_t allowed = 0;
    for (const char* name : {XKB_MOD_NAME_SHIFT, XKB_MOD_NAME_CTRL, XKB_MOD_NAME_ALT}) {
        const auto index = xkb_keymap_mod_get_index(map, name);
        if (index != XKB_MOD_INVALID) {
            allowed |= xkb_mod_mask_t{1} << index;
        }
    }
    const auto typeable = [&](xkb_keysym_t keysym) {
        for (auto key = xkb_keymap_min_keycode(map); key <= xkb_keymap_max_keycode(map); ++key) {
            if (group_ >= xkb_keymap_num_layouts_for_key(map, key)) {
                continue;
            }
            const auto levels = xkb_keymap_num_levels_for_key(map, key, group_);
            for (xkb_level_index_t level = 0; level < levels; ++level) {
                const xkb_keysym_t* symbols = nullptr;
                xkb_mod_mask_t mask{};
                if (xkb_keymap_key_get_syms_by_level(map, key, group_, level, &symbols) == 1 &&
                    symbols[0] == keysym &&
                    xkb_keymap_key_get_mods_for_level(map, key, group_, level, &mask, 1) == 1 &&
                    (mask & ~allowed) == 0) {
                    return true;
                }
            }
        }
        return false;
    };
    for (const char* p = text.c_str(); *p; p = g_utf8_next_char(p)) {
        const auto keysym = xkb_utf32_to_keysym(g_utf8_get_char(p));
        if (keysym == XKB_KEY_NoSymbol || !typeable(keysym)) {
            return false;
        }
    }
    return true;
}
bool EiSink::pump() {
    if (disconnected_) {
        advance_entry(); // fails an entry the connection took down
        if (clock_() < retry_at_) {
            return false;
        }
        if (!connect()) {
            retry_at_ = clock_() + retry_delay_;
            retry_delay_ = std::min(30.0, retry_delay_ * 2);
            return false;
        }
    }
    service_text();
    ei_dispatch(context_);
    while (auto* event = ei_get_event(context_)) {
        auto* device = ei_event_get_device(event);
        switch (ei_event_get_type(event)) {
        case EI_EVENT_SEAT_ADDED:
            ei_seat_bind_capabilities(ei_event_get_seat(event), EI_DEVICE_CAP_KEYBOARD, nullptr);
            break;
        case EI_EVENT_DEVICE_ADDED:
            if (!keyboard_ && ei_device_has_capability(device, EI_DEVICE_CAP_KEYBOARD)) {
                keyboard_ = ei_device_ref(device);
                read_keymap();
            }
            break;
        case EI_EVENT_KEYBOARD_MODIFIERS:
            if (device == keyboard_) {
                group_ = ei_event_keyboard_get_xkb_group(event);
                if (keymap_) {
                    const auto index = xkb_keymap_mod_get_index(keymap_.get(), XKB_MOD_NAME_NUM);
                    if (index != XKB_MOD_INVALID && index < 32) {
                        num_lock_ = (ei_event_keyboard_get_xkb_mods_locked(event) & (1u << index)) != 0;
                    }
                }
            }
            break;
        case EI_EVENT_DEVICE_RESUMED:
            if (device == keyboard_ && !disconnected_) {
                resumed_ = true;
                connect_deadline_ = 0;
                retry_delay_ = 1;
                ei_device_start_emulating(keyboard_, ++sequence_);
            }
            break;
        case EI_EVENT_DEVICE_PAUSED:
        case EI_EVENT_DEVICE_REMOVED:
            if (device == keyboard_) {
                // EIS releases keys when pausing/removing a device. Forget our
                // local holds too, so reconnecting cannot replay a stale chord.
                resumed_ = false;
                // Remember interruption even if RESUMED is in this same batch.
                // No new output is allowed until the app acknowledges and clears its holds.
                input_reset_ = true;
                held_.clear();
                num_lock_.reset();
                if (ei_event_get_type(event) == EI_EVENT_DEVICE_REMOVED) {
                    keyboard_ = ei_device_unref(keyboard_);
                    keymap_.reset();
                    group_ = 0;
                }
            }
            break;
        case EI_EVENT_DISCONNECT:
            connection_lost();
            break;
        default:
            break;
        }
        ei_event_unref(event);
    }
    if (!disconnected_ && connect_deadline_ != 0 && clock_() >= connect_deadline_) {
        connection_lost();
    }
    follow_focus();
    advance_entry();
    return resumed_ && !disconnected_;
}
void EiSink::read_keymap() {
    group_ = 0;
    num_lock_.reset();
    read_ei_keymap(keyboard_, xkb_, keymap_);
}
void read_ei_keymap(ei_device* keyboard, EiXkbContext& xkb, EiXkbMap& keymap) {
    keymap.reset();
    auto* map = ei_device_keyboard_get_keymap(keyboard);
    if (!map || ei_keymap_get_type(map) != EI_KEYMAP_TYPE_XKB) {
        return;
    }
    const auto size = ei_keymap_get_size(map);
    if (!size || size > 4 * 1024 * 1024) {
        return;
    }
    std::string text(size, '\0');
    if (pread(ei_keymap_get_fd(map), text.data(), size, 0) != static_cast<ssize_t>(size)) {
        return;
    }
    if (!xkb) {
        xkb.reset(xkb_context_new(XKB_CONTEXT_NO_FLAGS));
    }
    if (!xkb) {
        return;
    }
    keymap.reset(xkb_keymap_new_from_string(xkb.get(), text.c_str(), XKB_KEYMAP_FORMAT_TEXT_V1,
                                            XKB_KEYMAP_COMPILE_NO_FLAGS));
}
int EiSink::shortcut_code(xkb_keysym_t symbol, int fallback) {
    pump();
    return ei_shortcut_code(keymap_.get(), group_, symbol, fallback);
}
int ei_shortcut_code(xkb_keymap* keymap, xkb_layout_index_t active_group, xkb_keysym_t symbol,
                     int fallback) {
    if (!keymap) {
        return fallback;
    }
    // Prefer the current target group. If it is non-Latin, applications usually
    // use a Latin group's physical counterpart for Ctrl shortcuts. Never switch
    // the compositor's group or alter its keyboard configuration here.
    const auto groups = xkb_keymap_num_layouts(keymap);
    for (xkb_layout_index_t pass = 0; pass <= groups; ++pass) {
        const auto group = pass == 0 ? active_group : pass - 1;
        if (group >= groups || (pass && group == active_group)) {
            continue;
        }
        for (auto code = xkb_keymap_min_keycode(keymap); code <= xkb_keymap_max_keycode(keymap);
             ++code) {
            const xkb_keysym_t* symbols = nullptr;
            const int count = xkb_keymap_key_get_syms_by_level(keymap, code, group, 0, &symbols);
            for (int i = 0; i < count; ++i) {
                if (xkb_keysym_to_lower(symbols[i]) == symbol && code >= 8) {
                    return static_cast<int>(code - 8);
                }
            }
        }
    }
    return fallback;
}
bool EiSink::take_input_reset() {
    const bool reset = input_reset_;
    input_reset_ = false;
    return reset;
}
void EiSink::send(int code, int value) {
    // EIS carries physical down/up transitions; the compositor owns repeat.
    if (!pump() || input_reset_ || value == 2) {
        return;
    }
    if (value == 1) {
        if ((text_ && text_->busy()) || entering()) {
            return; // A native down cannot overtake unresolved Unicode delivery.
        }
        if (!held_.insert(code).second) {
            return;
        }
    } else if (!held_.erase(code)) {
        return;
    }
    ei_device_keyboard_key(keyboard_, static_cast<std::uint32_t>(code), value != 0);
    ei_device_frame(keyboard_, ei_now(context_));
    ei_dispatch(context_);
}
EiSink::~EiSink() {
    if (resumed_ && !disconnected_ && keyboard_) {
        for (int code : held_) {
            ei_device_keyboard_key(keyboard_, static_cast<std::uint32_t>(code), false);
        }
        ei_device_frame(keyboard_, ei_now(context_));
        ei_device_stop_emulating(keyboard_);
        ei_dispatch(context_);
    }
    if (keyboard_) {
        ei_device_unref(keyboard_);
    }
    if (context_) {
        ei_unref(context_);
    }
}
} // namespace framekeyboard
