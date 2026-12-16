#include "sequence.hpp"
#include "simulator.hpp"
#include <algorithm>
#include <glib.h>
#include <limits>

namespace framekeyboard::simulator {
std::optional<std::vector<SequenceKey>> parse_key_sequence(const std::string& text, std::string& error) {
    error.clear();
    if (text.find('\0') != std::string::npos ||
        !g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr)) {
        error = "The sequence must be valid text.";
        return {};
    }
    static const std::string plain = "`1234567890-=[]\\;',./";
    static const std::string shifted = "~!@#$%^&*()_+{}|:\"<>?";
    static const std::vector<std::string> actions = {
        "Backquote",    "Digit1",    "Digit2",    "Digit3", "Digit4", "Digit5", "Digit6",
        "Digit7",       "Digit8",    "Digit9",    "Digit0", "Minus",  "Equal",  "BracketLeft",
        "BracketRight", "Backslash", "Semicolon", "Quote",  "Comma",  "Period", "Slash"};
    std::vector<SequenceKey> result;
    for (const char* at = text.c_str(); *at; at = g_utf8_next_char(at)) {
        const auto character = g_utf8_get_char(at);
        SequenceKey key;
        if (character == ' ' || character == 0x2423) {
            key.action = "Space";
        } else if ((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z')) {
            key.shift = character >= 'A' && character <= 'Z';
            key.action =
                "Key" +
                std::string(1, static_cast<char>(g_ascii_toupper(static_cast<gchar>(character))));
        } else if (character < 128) {
            const char c = static_cast<char>(character);
            const auto unshifted = plain.find(c), with_shift = shifted.find(c);
            if (unshifted != std::string::npos) {
                key.action = actions[unshifted];
            } else if (with_shift != std::string::npos) {
                key.action = actions[with_shift];
                key.shift = true;
            }
        }
        if (key.action.empty()) {
            error = "Use one line of physical letters, numbers, US punctuation, spaces or ␣.";
            return {};
        }
        result.push_back(std::move(key));
        if (result.size() > 1024) {
            error = "The sequence is limited to 1024 key presses.";
            return {};
        }
    }
    if (result.empty()) {
        error = "Enter a physical key sequence first.";
        return {};
    }
    return result;
}

Rect Simulator::sequence_bounds() {
    return {16, 900, 1360, 52};
}
Rect Simulator::sequence_button() {
    return {1388, 900, 196, 52};
}

void Simulator::sequence_text(const std::string& text) {
    if (!sequence_focused_) {
        return;
    }
    cancel_sequence();
    const auto selection = sequence_.selection();
    const auto removed = selection ? selection->second - selection->first : 0;
    if (text.size() > 16384 || sequence_.text().size() - removed > 16384 - text.size()) {
        sequence_status_ = "The sequence editor is limited to 16 KiB.";
    } else {
        sequence_.insert(text);
        sequence_status_.clear();
    }
    redraw_ = true;
}

void Simulator::sequence_paste(std::string text) {
    // Code-block Copy often supplies a final line ending. Remove only that
    // ending, never the Space/tone key immediately before it or internal lines.
    if (text.ends_with("\r\n")) {
        text.resize(text.size() - 2);
    } else if (text.ends_with('\n')) {
        text.pop_back();
    }
    sequence_text(text);
}

void Simulator::sequence_key(const std::string& key, bool shift, bool control, double now) {
    if (!sequence_focused_) {
        return;
    }
    if (key == "Enter") {
        if (!sequence_running()) {
            start_sequence(now);
        }
        return;
    }
    cancel_sequence();
    if (key == "Escape" || key == "Tab") {
        sequence_focused_ = false;
    } else if (control && key == "KeyA") {
        sequence_.select_all();
    } else if (key == "Backspace") {
        if (control && !sequence_.selection()) {
            sequence_.move_horizontal(-1, true, true);
        }
        sequence_.erase_backward();
    } else if (key == "Delete") {
        if (control && !sequence_.selection()) {
            sequence_.move_horizontal(1, true, true);
        }
        sequence_.erase_forward();
    } else if (key == "ArrowLeft" || key == "ArrowRight") {
        sequence_.move_horizontal(key == "ArrowLeft" ? -1 : 1, shift, control);
    } else if (key == "Home" || key == "End") {
        sequence_.move_line_edge(key == "End", shift, true);
    }
    redraw_ = true;
}

std::optional<std::pair<double, double>> Simulator::sequence_key_point(const std::string& action) {
    const auto view = app_->input_view();
    const auto found =
        std::find_if(view.layout->keys.begin(), view.layout->keys.end(), [&](const Key& key) {
            return key.action_kind == ActionKind::Key && key.action == action;
        });
    if (found == view.layout->keys.end()) {
        return {};
    }
    const auto bounds = panel_rect(view, found->bounds);
    const double x = bounds.x + bounds.width / 2, y = bounds.y + bounds.height / 2;
    const auto* hit = app_->renderer.hit_key(view, x, y);
    if (!hit || hit->action_kind != ActionKind::Key || hit->action != action) {
        return {};
    }
    return std::pair{x, y + popup_margin};
}

bool Simulator::start_sequence(double now) {
    if (sequence_running()) {
        return false;
    }
    auto parsed = parse_key_sequence(sequence_.text(), sequence_status_);
    if (!parsed) {
        redraw_ = true;
        return false;
    }
    const auto view = app_->view();
    if (hold_ || (view.keyboard && (view.keyboard->caps() || !view.keyboard->modifiers().empty())) ||
        std::any_of(pointers_.begin(), pointers_.end(),
                    [&](const auto& p) { return app_->pointer_pressed(p.first); })) {
        sequence_status_ = "Release held keys, modifiers and Caps Lock before Type.";
        redraw_ = true;
        return false;
    }
    for (const auto& key : *parsed) {
        if (!sequence_key_point(key.action) || (key.shift && !sequence_key_point("ShiftLeft"))) {
            sequence_status_ = "A sequence key is unavailable. Use a full keyboard and close menus.";
            redraw_ = true;
            return false;
        }
    }
    replay_ = Replay{std::move(*parsed), app_->selection(), *view.layout, 0, now, 0, {}, {}};
    sequence_status_ = "Typing. Cancel or Esc stops without clearing the composition.";
    redraw_ = true;
    return true;
}

void Simulator::cancel_sequence() {
    if (!replay_) {
        return;
    }
    // Release our two pointers before forgetting their coordinates or changing
    // a profile. Manual pointers and the composition remain the app's own.
    app_->cancel_pointer(replay_pointer);
    app_->cancel_pointer(replay_shift_pointer);
    pointers_.erase(replay_pointer);
    pointers_.erase(replay_shift_pointer);
    replay_.reset();
    sequence_status_ = "Stopped. The partial composition is unchanged.";
    redraw_ = true;
}

void Simulator::window_focus_lost() {
    cancel_sequence();
    sequence_focused_ = false;
    redraw_ = true;
}

void Simulator::advance_sequence(double now) {
    if (!replay_) {
        return;
    }
    if (app_->selection() != replay_->selection || *app_->view().layout != replay_->layout) {
        cancel_sequence();
        return;
    }
    auto& replay = *replay_;
    if (now < replay.due) {
        return;
    }
    if (replay.pressed) {
        pointer_up(replay_pointer, replay.pressed->first, replay.pressed->second);
        if (replay.shift) {
            pointer_up(replay_shift_pointer, replay.shift->first, replay.shift->second);
        }
        replay.pressed.reset();
        replay.shift.reset();
        ++replay.index;
        if (replay.index == replay.keys.size()) {
            const auto count = replay.index;
            pointers_.erase(replay_pointer);
            pointers_.erase(replay_shift_pointer);
            replay_.reset();
            sequence_status_ = "Typed " + std::to_string(count) + " keys. No extra commit was sent.";
        } else {
            // Never catch up missed timers with a burst after a slow frame.
            constexpr double intervals[] = {.28, .32, .36, .30};
            const auto last = replay.index - 1;
            replay.due = std::max(now + .05, replay.started + intervals[last % 4] +
                                                 (replay.index % 12 == 0 ? .5 : 0));
        }
    } else {
        const auto& key = replay.keys[replay.index];
        const auto point = sequence_key_point(key.action);
        const auto shift = key.shift ? sequence_key_point("ShiftLeft") : std::nullopt;
        if (!point || (key.shift && !shift)) {
            cancel_sequence();
            return;
        }
        replay.pressed = point;
        replay.shift = shift;
        replay.started = now;
        replay.due = now + .045;
        if (shift) {
            pointer_move(replay_shift_pointer, shift->first, shift->second);
            pointer_down(replay_shift_pointer, shift->first, shift->second, now);
        }
        pointer_move(replay_pointer, point->first, point->second);
        pointer_down(replay_pointer, point->first, point->second, now);
    }
    redraw_ = true;
}
} // namespace framekeyboard::simulator
