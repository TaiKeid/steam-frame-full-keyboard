#include "framekeyboard/settings_ui.hpp"

#include <algorithm>
#include <cmath>

namespace framekeyboard {
namespace {
// Three cards show in full and about 100 px of the fourth is cut off at the
// right edge, so the row visibly scrolls (docs/dictation.md, Settings).
constexpr double card_width = 470, card_gap = 18, row_height = 76, menu_row_height = 52;
// Rows are space-between: labels start at the left inset, controls end at the
// right inset, clear of the card's vertical scrollbar.
constexpr double row_left = 30, row_right = 24, label_gap = 14, dropdown_width = 290, checkbox_size = 56;
constexpr double narrow_width = 170;
// A row that belongs to the one above it starts this much further in; its
// group's guide line runs down between the two left edges.
constexpr double child_indent = 24, guide_offset = 6, guide_width = 2;
constexpr int visible_choices = 5;
bool intersects(Rect a, Rect b) {
    return a.x < b.x + b.width && a.x + a.width > b.x && a.y < b.y + b.height && a.y + a.height > b.y;
}
} // namespace
// Keep pointer capture and scroll offsets while an existing progress label changes.
void SettingsUi::set_note(const std::string& id, std::string note) {
    for (auto& card : cards_) {
        for (auto& field : card.fields) {
            if (field.id == id) {
                if (field.note != note) {
                    ++revision_;
                }
                field.note = std::move(note);
                return;
            }
        }
    }
}

void SettingsUi::set_cards(std::vector<SettingsCard> cards) {
    choice_remainder_ = 0;
    capture_.reset();
    ++revision_;
    cards_ = std::move(cards);
    horizontal_ = std::clamp(horizontal_, 0.0, horizontal_limit());
    horizontal_target_ = std::clamp(horizontal_target_, 0.0, horizontal_limit());
    for (std::size_t i = 0; i < cards_.size(); ++i) {
        auto& offset = vertical_[cards_[i].id];
        offset = std::clamp(offset, 0.0, vertical_limit(i));
        auto& target = vertical_target_[cards_[i].id];
        target = std::clamp(target, 0.0, vertical_limit(i));
    }
    if (const auto* field = open_field_definition(); field && !field->choices.empty()) {
        first_choice_ = std::clamp(
            first_choice_, 0, std::max(0, static_cast<int>(field->choices.size()) - visible_choices));
    } else {
        close_popup();
    }
}
Rect SettingsUi::card_bounds(std::size_t i) const {
    return {viewport.x + static_cast<double>(i) * (card_width + card_gap) - horizontal_, viewport.y,
            card_width, viewport.height};
}
Rect SettingsUi::body(std::size_t i) const {
    const auto r = card_bounds(i);
    return {std::max(r.x + 12, viewport.x), r.y + 52,
            std::max(0.0, std::min(r.x + r.width - 12, viewport.x + viewport.width) -
                              std::max(r.x + 12, viewport.x)),
            r.height - 68};
}
Rect SettingsUi::field_bounds(std::size_t i, std::size_t field) const {
    const auto r = card_bounds(i);
    const auto& definition = cards_[i].fields[field];
    // A segmented row under its parent gives up the indent, so its label
    // keeps the room it had.
    const double indent =
        definition.child && definition.style == ControlStyle::Segment ? child_indent : 0;
    const double width = definition.style == ControlStyle::Checkbox ? checkbox_size
                         : definition.width > 0                     ? definition.width - indent
                         : definition.narrow                        ? narrow_width
                                                                    : dropdown_width;
    return {r.x + r.width - row_right - width,
            r.y + 68 + static_cast<double>(field) * row_height - vertical_.at(cards_[i].id), width, 56};
}
double SettingsUi::vertical_limit(std::size_t i) const {
    // Rows start 68 below the card's top, each a row_height apart less its
    // trailing gap; body() clips them 16 above the card's bottom.
    const double content = 68 + static_cast<double>(cards_[i].fields.size()) * row_height - 20;
    return std::max(0.0, content - (viewport.height - 16));
}
double SettingsUi::horizontal_limit() const {
    return std::max(0.0, static_cast<double>(cards_.size()) * (card_width + card_gap) - card_gap -
                             viewport.width);
}
const SettingField* SettingsUi::open_field_definition() const {
    for (const auto& card : cards_) {
        for (const auto& field : card.fields) {
            if (field.id == open_field_) {
                return &field;
            }
        }
    }
    return nullptr;
}
std::optional<Rect> SettingsUi::popup_bounds() const {
    const auto* field = open_field_definition();
    if (!field || field->choices.empty()) {
        return {};
    }
    for (std::size_t i = 0; i < cards_.size(); ++i) {
        for (std::size_t j = 0; j < cards_[i].fields.size(); ++j) {
            if (cards_[i].fields[j].id == open_field_) {
                const auto r = field_bounds(i, j);
                const double height =
                    menu_row_height * std::min(visible_choices, static_cast<int>(field->choices.size()));
                double y = r.y + r.height + 4;
                if (y + height > panel_height + popup_margin - 4) {
                    y = r.y - height - 4;
                }
                return Rect{std::clamp(r.x, 8.0, panel_width - r.width - 8), y, r.width, height};
            }
        }
    }
    return {};
}
std::vector<SettingsUi::Scrollbar> SettingsUi::scrollbars() const {
    std::vector<Scrollbar> result;
    if (horizontal_limit() > 0) {
        const Rect track{viewport.x, viewport.y + viewport.height + 6, viewport.width, 10};
        const double length = track.width * track.width / (track.width + horizontal_limit());
        result.push_back({"scroll-cards",
                          track,
                          {track.x + horizontal_ / horizontal_limit() * (track.width - length), track.y,
                           length, track.height},
                          horizontal_limit(),
                          horizontal_,
                          0,
                          true});
    }
    for (std::size_t i = 0; i < cards_.size(); ++i) {
        if (vertical_limit(i) == 0) {
            continue;
        }
        const auto r = card_bounds(i);
        const Rect track{r.x + r.width - 10, r.y + 52, 6, r.height - 68};
        if (!viewport.contains(track.x, track.y) ||
            !viewport.contains(track.x + track.width - 1, track.y)) {
            continue;
        }
        const auto offset = vertical_.at(cards_[i].id);
        const double length = track.height * track.height / (track.height + vertical_limit(i));
        result.push_back({"scroll-" + cards_[i].id,
                          track,
                          {track.x, track.y + offset / vertical_limit(i) * (track.height - length),
                           track.width, length},
                          vertical_limit(i),
                          offset,
                          i,
                          false});
    }
    const auto* field = open_field_definition();
    const auto popup = popup_bounds();
    if (field && popup && field->choices.size() > visible_choices) {
        const Rect track{popup->x + popup->width - 8, popup->y, 6, popup->height};
        const double limit = static_cast<double>(field->choices.size() - visible_choices);
        const double length =
            track.height * visible_choices / static_cast<double>(field->choices.size());
        result.push_back(
            {"scroll-menu",
             track,
             {track.x, track.y + first_choice_ / limit * (track.height - length), track.width, length},
             limit,
             static_cast<double>(first_choice_),
             0,
             false});
    }
    return result;
}
void SettingsUi::append(PanelView& view) const {
    for (std::size_t i = 0; i < cards_.size(); ++i) {
        const auto r = card_bounds(i);
        if (!intersects(r, viewport)) {
            continue;
        }
        view.cards.push_back({cards_[i].title, r});
        const auto clip = body(i);
        for (std::size_t j = 0; j < cards_[i].fields.size(); ++j) {
            const auto& field = cards_[i].fields[j];
            const auto bounds = field_bounds(i, j);
            const double left = row_left + (field.child ? child_indent : 0);
            if (field.child && (j == 0 || !cards_[i].fields[j - 1].child)) {
                // A group of rows under their parent: one line from just under
                // the parent's row to the foot of the last of them.
                std::size_t last = j;
                bool usable = false;
                for (std::size_t k = j; k < cards_[i].fields.size() && cards_[i].fields[k].child; ++k) {
                    last = k;
                    usable |= cards_[i].fields[k].enabled;
                }
                const double top = bounds.y - 12, bottom = field_bounds(i, last).y + 56;
                const Rect line{r.x + row_left + guide_offset - guide_width / 2, top, guide_width,
                                bottom - top};
                if (intersects(line, clip)) {
                    view.settings_guides.push_back({line, clip, usable});
                }
            }
            if (field.style == ControlStyle::Note) {
                const Rect text{r.x + left, bounds.y, r.width - left - row_right, bounds.height};
                if (intersects(text, clip)) {
                    view.field_labels.push_back(
                        {field.label, text, clip, true, field.enabled, 16, true, !field.plain});
                }
                continue;
            }
            const double label_width = bounds.x - label_gap - (r.x + left);
            // A note becomes a smaller second line, keeping the row one control high.
            const bool noted = !field.note.empty();
            const Rect text{r.x + left, bounds.y + (noted ? 2 : 0), label_width,
                            noted ? 30 : bounds.height};
            if (intersects(text, clip)) {
                view.field_labels.push_back({field.label, text, clip, true, field.enabled});
            }
            if (noted) {
                const Rect note{r.x + left, bounds.y + 32, label_width, 22};
                if (intersects(note, clip)) {
                    view.field_labels.push_back({field.note, note, clip, true, field.enabled, 16});
                    // A translated note may take a second line in the gap to the next row.
                    view.field_labels.back().below = bounds.y + row_height - 4 - (note.y + note.height);
                }
            }
            if (intersects(bounds, clip) && field.style == ControlStyle::Segment) {
                const double width = bounds.width / static_cast<double>(field.choices.size());
                for (std::size_t k = 0; k < field.choices.size(); ++k) {
                    const auto& choice = field.choices[k];
                    view.controls.push_back(
                        {field.id + ":" + choice.id,
                         choice.name,
                         {bounds.x + static_cast<double>(k) * width, bounds.y, width, bounds.height},
                         choice.id == field.value,
                         choice.icon,
                         field.style,
                         clip,
                         field.enabled});
                    auto& segment = view.controls.back();
                    segment.action = field.action;
                    segment.action.index = static_cast<int>(k);
                    segment.action.value = choice.id;
                    segment.segments = static_cast<int>(field.choices.size());
                }
            } else if (intersects(bounds, clip)) {
                const auto selected =
                    std::find_if(field.choices.begin(), field.choices.end(),
                                 [&](const SettingChoice& choice) { return choice.id == field.value; });
                const auto name = selected == field.choices.end() ? field.value : selected->name;
                view.controls.push_back({field.id, name, bounds, field.checked,
                                         field.pops ? Icon::PopOut : Icon::None, field.style, clip,
                                         field.enabled});
                view.controls.back().busy = field.busy;
                view.controls.back().action =
                    field.style == ControlStyle::Dropdown && !field.pops
                        ? ControlAction{ControlKind::ToggleDropdown, 0, field.id}
                        : field.action;
            }
        }
    }
    view.popup = popup_bounds();
    if (const auto* field = open_field_definition(); view.popup && field) {
        const int count = static_cast<int>(field->choices.size());
        for (int i = first_choice_; i < std::min(first_choice_ + visible_choices, count); ++i) {
            const auto& choice = field->choices[static_cast<std::size_t>(i)];
            view.controls.push_back(
                {"choose:" + field->id + ":" + choice.id,
                 choice.name,
                 {view.popup->x, view.popup->y + (i - first_choice_) * menu_row_height,
                  view.popup->width - 10, menu_row_height},
                 choice.id == field->value,
                 Icon::None,
                 ControlStyle::MenuItem});
            view.controls.back().enabled = choice.enabled;
            view.controls.back().action = field->action;
            view.controls.back().action.value = choice.id;
        }
    }
    for (const auto& bar : scrollbars()) {
        // Selected while dragged, so it stays lit off the thumb too.
        view.controls.push_back({bar.id, "", bar.thumb, capture_ && capture_->bar.id == bar.id,
                                 Icon::None, ControlStyle::Scrollbar});
        if (bar.id == "scroll-menu") {
            view.controls.back().action.kind = ControlKind::ScrollMenu;
        }
    }
}
void SettingsUi::close_popup() {
    if (capture_ && capture_->bar.id == "scroll-menu") {
        capture_.reset();
    }
    if (drag_ && drag_->menu) {
        drag_.reset(); // It ends with its list, not moving the next one.
    }
    open_field_.clear();
    first_choice_ = 0;
    choice_remainder_ = 0;
}
void SettingsUi::reset() {
    cancel();
    horizontal_ = horizontal_target_ = 0;
    for (auto& [id, offset] : vertical_) {
        offset = 0;
    }
    for (auto& [id, offset] : vertical_target_) {
        offset = 0;
    }
}
bool SettingsUi::tick(double now) {
    const double elapsed = last_tick_ < 0 ? 0 : std::clamp(now - last_tick_, 0.0, .1);
    last_tick_ = now;
    bool moved = ease_scroll(horizontal_, horizontal_target_, elapsed);
    for (auto& [id, target] : vertical_target_) {
        moved |= ease_scroll(vertical_[id], target, elapsed);
    }
    return moved;
}
void SettingsUi::toggle(const std::string& id) {
    if (open_field_ == id) {
        close_popup();
        return;
    }
    close_popup();
    open_field_ = id;
    if (const auto* field = open_field_definition(); field && !field->choices.empty()) {
        const auto it =
            std::find_if(field->choices.begin(), field->choices.end(),
                         [&](const SettingChoice& choice) { return choice.id == field->value; });
        const int selected = static_cast<int>(it - field->choices.begin());
        first_choice_ = std::clamp(
            selected, 0, std::max(0, static_cast<int>(field->choices.size()) - visible_choices));
    } else {
        close_popup();
    }
}
bool SettingsUi::scroll(double x, double y, double dx, double dy) {
    if (!std::isfinite(dx) || !std::isfinite(dy)) {
        return false;
    }
    if (popup_open()) {
        if (const auto popup = popup_bounds(); popup && popup->contains(x, y)) {
            const auto* field = open_field_definition();
            const int limit = std::max(0, static_cast<int>(field->choices.size()) - visible_choices);
            const int old = first_choice_;
            choice_remainder_ += std::clamp(dy, -static_cast<double>(limit), static_cast<double>(limit));
            // Keep sub-row motion instead of rounding every event separately.
            // The tolerance handles sums such as ten binary floating-point .1s.
            const int steps =
                static_cast<int>(std::trunc(choice_remainder_ + std::copysign(1e-9, choice_remainder_)));
            first_choice_ = std::clamp(first_choice_ + steps, 0, limit);
            choice_remainder_ -= steps;
            if (drag_ && drag_->menu) {
                drag_->first += first_choice_ - old; // A held drag goes on from here.
            }
            if (std::abs(choice_remainder_) < 1e-9 || (first_choice_ == 0 && choice_remainder_ < 0) ||
                (first_choice_ == limit && choice_remainder_ > 0)) {
                choice_remainder_ = 0; // Discard overscroll so reversing responds immediately.
            }
            return first_choice_ != old;
        }
        return false; // A popup owns scrolling until selection or dismissal.
    }
    if (!viewport.contains(x, y) &&
        !Rect{viewport.x, viewport.y + viewport.height, viewport.width, 18}.contains(x, y)) {
        return false;
    }
    if (dx == 0) {
        for (std::size_t i = 0; i < cards_.size(); ++i) {
            if (card_bounds(i).contains(x, y) && vertical_limit(i) > 0) {
                auto& target = vertical_target_[cards_[i].id];
                const double old = target;
                target = std::clamp(target + dy * 52, 0.0, vertical_limit(i));
                return target != old;
            }
        }
    }
    const double old = horizontal_target_;
    horizontal_target_ =
        std::clamp(horizontal_target_ + (dx != 0 ? dx : dy) * 100, 0.0, horizontal_limit());
    return horizontal_target_ != old;
}
bool SettingsUi::scrolls_at(double x, double y) const {
    if (popup_open()) {
        const auto popup = popup_bounds();
        const auto* field = open_field_definition();
        return popup && popup->contains(x, y) && field &&
               field->choices.size() > static_cast<std::size_t>(visible_choices);
    }
    if (!viewport.contains(x, y) &&
        !Rect{viewport.x, viewport.y + viewport.height, viewport.width, 18}.contains(x, y)) {
        return false;
    }
    if (horizontal_limit() > 0) {
        return true;
    }
    for (std::size_t i = 0; i < cards_.size(); ++i) {
        if (card_bounds(i).contains(x, y) && vertical_limit(i) > 0) {
            return true;
        }
    }
    return false;
}
bool SettingsUi::down(unsigned pointer, double x, double y) {
    for (const auto& bar : scrollbars()) {
        if ((!popup_open() || bar.id == "scroll-menu") && bar.track.contains(x, y)) {
            if (!capture_) {
                if (bar.id == "scroll-menu") {
                    choice_remainder_ = 0;
                }
                capture_ = Capture{pointer, bar, bar.horizontal ? x : y, bar.offset};
                if (!bar.thumb.contains(x, y)) {
                    // Clicking the track centers the thumb at the laser/mouse.
                    capture_->start = (bar.horizontal ? bar.thumb.x + bar.thumb.width / 2
                                                      : bar.thumb.y + bar.thumb.height / 2);
                    move(pointer, x, y);
                }
            }
            return true;
        }
    }
    if (popup_open() && !drag_ && !capture_) {
        // A drag on an open list scrolls it, as one on the cards scrolls
        // them; a tap still chooses.
        if (const auto popup = popup_bounds(); popup && popup->contains(x, y)) {
            Drag drag;
            drag.pointer = pointer;
            drag.x = x;
            drag.y = y;
            drag.menu = true;
            drag.first = first_choice_;
            drag_ = drag;
        }
        return false;
    }
    if (!popup_open() && !drag_ && !capture_ && viewport.contains(x, y)) {
        Drag drag;
        drag.pointer = pointer;
        drag.x = x;
        drag.y = y;
        drag.horizontal = horizontal_;
        for (std::size_t i = 0; i < cards_.size(); ++i) {
            if (card_bounds(i).contains(x, y) && vertical_limit(i) > 0) {
                drag.card = i;
                drag.vertical = vertical_[cards_[i].id];
            }
        }
        drag_ = drag;
    }
    return false;
}
bool SettingsUi::move(unsigned pointer, double x, double y) {
    if (drag_ && drag_->pointer == pointer) {
        auto& drag = *drag_;
        const double dx = x - drag.x, dy = y - drag.y;
        if (!drag.active && std::hypot(dx, dy) > 12) {
            drag.active = true;
            // Up and down scroll the card under the press when it can;
            // otherwise the row follows the laser sideways.
            drag.sideways = !drag.menu && (std::abs(dx) > std::abs(dy) || !drag.card);
        }
        if (!drag.active) {
            return false;
        }
        if (drag.menu) {
            // The rows follow the laser, as a touch list follows a finger.
            const auto* field = open_field_definition();
            const int limit =
                field ? std::max(0, static_cast<int>(field->choices.size()) - visible_choices) : 0;
            choice_remainder_ = 0;
            first_choice_ =
                std::clamp(drag.first + static_cast<int>(std::lround(-dy / menu_row_height)), 0, limit);
            return true;
        }
        if (drag.sideways) {
            horizontal_ = horizontal_target_ = std::clamp(drag.horizontal - dx, 0.0, horizontal_limit());
        } else {
            const auto& id = cards_[*drag.card].id;
            vertical_[id] = vertical_target_[id] =
                std::clamp(drag.vertical - dy, 0.0, vertical_limit(*drag.card));
        }
        return true;
    }
    if (!capture_ || capture_->pointer != pointer) {
        return false;
    }
    const auto& bar = capture_->bar;
    const double travel =
        bar.horizontal ? bar.track.width - bar.thumb.width : bar.track.height - bar.thumb.height;
    const double offset =
        std::clamp(capture_->offset + ((bar.horizontal ? x : y) - capture_->start) * bar.limit / travel,
                   0.0, bar.limit);
    if (bar.id == "scroll-menu") {
        choice_remainder_ = 0;
        first_choice_ = static_cast<int>(std::round(offset));
    } else if (bar.horizontal) {
        horizontal_ = horizontal_target_ = offset;
    } else {
        vertical_[cards_[bar.card].id] = vertical_target_[cards_[bar.card].id] = offset;
    }
    return true;
}
bool SettingsUi::up(unsigned pointer) {
    if (drag_ && drag_->pointer == pointer) {
        const bool active = drag_->active;
        drag_.reset();
        return active; // a drag's release is not a click
    }
    if (capture_ && capture_->pointer == pointer) {
        capture_.reset();
        return true;
    }
    return false;
}
void SettingsUi::cancel_pointer(unsigned pointer) {
    up(pointer);
}
void SettingsUi::cancel() {
    capture_.reset();
    drag_.reset();
    close_popup();
}
} // namespace framekeyboard
